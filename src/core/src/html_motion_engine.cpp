#include "mortalsc/html_motion_engine.h"

#include "mortalsc/app_paths.h"
#include "mortalsc/html_motion_templates.h"
#include "mortalsc/json_lite.h"

#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>

#ifdef MORTALSC_WEBVIEW2
#include <wrl/event.h>
#include <WebView2.h>
#include <WebView2EnvironmentOptions.h>
#endif

namespace mortalsc {

namespace {

constexpr UINT WM_APP_TASK = WM_APP + 0x401;
constexpr DWORD kEnvTimeoutMs = 60000;
constexpr DWORD kFrameTimeoutMs = 15000;
constexpr const char kOfficialPage[] = "https://developer.microsoft.com/microsoft-edge/webview2/";
constexpr uintmax_t kMaxImageBytes = 32ull * 1024ull * 1024ull;

// Test seam (see HtmlMotionEngine::SetDisabledForTest).
std::atomic<bool> gDisabledForTest{false};

std::string WideToUtf8Local(std::wstring_view wide) {
    if (wide.empty()) return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), len, nullptr, nullptr);
    return out;
}

std::string Base64Encode(const uint8_t* data, size_t size) {
    static const char* kTable = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((size + 2) / 3) * 4);
    size_t i = 0;
    while (i + 2 < size) {
        const uint32_t v = (static_cast<uint32_t>(data[i]) << 16) | (static_cast<uint32_t>(data[i + 1]) << 8) | data[i + 2];
        out.push_back(kTable[(v >> 18) & 63]);
        out.push_back(kTable[(v >> 12) & 63]);
        out.push_back(kTable[(v >> 6) & 63]);
        out.push_back(kTable[v & 63]);
        i += 3;
    }
    if (i + 1 == size) {
        const uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        out.push_back(kTable[(v >> 18) & 63]);
        out.push_back(kTable[(v >> 12) & 63]);
        out.append("==");
    } else if (i + 2 == size) {
        const uint32_t v = (static_cast<uint32_t>(data[i]) << 16) | (static_cast<uint32_t>(data[i + 1]) << 8);
        out.push_back(kTable[(v >> 18) & 63]);
        out.push_back(kTable[(v >> 12) & 63]);
        out.push_back(kTable[(v >> 6) & 63]);
        out.push_back('=');
    }
    return out;
}

std::vector<uint8_t> Base64Decode(const std::string& text) {
    std::vector<uint8_t> out;
    out.reserve(text.size() / 4 * 3);
    int val = 0, valb = -8;
    for (char c : text) {
        if (c == '=' || c == '\n' || c == '\r' || c == ' ') break;
        int d;
        if (c >= 'A' && c <= 'Z') d = c - 'A';
        else if (c >= 'a' && c <= 'z') d = c - 'a' + 26;
        else if (c >= '0' && c <= '9') d = c - '0' + 52;
        else if (c == '+') d = 62;
        else if (c == '/') d = 63;
        else return {};
        val = (val << 6) | d;
        valb += 6;
        if (valb >= 0) {
            out.push_back(static_cast<uint8_t>((val >> valb) & 0xFF));
            valb -= 8;
        }
    }
    return out;
}

uint64_t Fnv1a64(const std::string& s) {
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ull;
    }
    return h;
}

std::string Hex16(uint64_t v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

std::string ExeStem() {
    wchar_t path[MAX_PATH * 2] = {};
    const DWORD n = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
    std::wstring p(path, n);
    const size_t slash = p.find_last_of(L"\\/");
    if (slash != std::wstring::npos) p = p.substr(slash + 1);
    const size_t dot = p.find_last_of(L'.');
    if (dot != std::wstring::npos) p = p.substr(0, dot);
    return WideToUtf8Local(p);
}

// WebView2 user data folder: one per executable stem (a folder hosts one
// browser process with one set of options), under the profile config folder
// (<profile>\.mortalsc\webview2, so the MORTALSC_PROFILE_ROOT test isolation
// override applies as for the rest of the profile data). `suffix` ("" or
// "-<pid>") separates parallel instances of the same executable.
std::wstring UserDataFolder(const std::string& suffix) {
    const std::filesystem::path root = PathFromUtf8(GetConfigDirUtf8()) / L"webview2";
    std::error_code ec;
    std::filesystem::create_directories(root, ec);
    return (root / PathFromUtf8(ExeStem() + suffix)).wstring();
}

const char* ImageMimeFromPath(const std::string& pathUtf8) {
    std::string ext;
    const size_t dot = pathUtf8.find_last_of('.');
    if (dot != std::string::npos) {
        ext = pathUtf8.substr(dot + 1);
        std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    }
    if (ext == "jpg" || ext == "jpeg") return "image/jpeg";
    if (ext == "webp") return "image/webp";
    if (ext == "gif") return "image/gif";
    if (ext == "bmp") return "image/bmp";
    return "image/png";
}

// Reads an image file (max 32 MB) and returns it as a data URL, "" on failure.
std::string ReadImageDataUrl(const std::filesystem::path& p) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(p, ec)) return {};
    const uintmax_t size = std::filesystem::file_size(p, ec);
    if (ec || size == 0 || size > kMaxImageBytes) return {};
    std::ifstream in(p, std::ios::binary);
    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (static_cast<size_t>(in.gcount()) != bytes.size()) return {};
    return std::string("data:") + ImageMimeFromPath(PathToUtf8(p)) + ";base64," + Base64Encode(bytes.data(), bytes.size());
}

// Lower-cased copy of a URI (ASCII letters; schemes and the host are ASCII).
std::wstring LowerAscii(std::wstring s) {
    for (auto& ch : s) {
        if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch + 32);
    }
    return s;
}

// The offline document may load exactly two things: itself (about:blank,
// set through NavigateToString) and inline data: images. Everything else --
// http(s), ws(s), file, blob, custom schemes, in any letter case -- is
// blocked.
bool IsAllowedOfflineUri(const std::wstring& uri) {
    const std::wstring u = LowerAscii(uri);
    return u == L"about:blank" ||
           u.rfind(L"about:blank#", 0) == 0 ||
           u.rfind(L"about:blank?", 0) == 0 ||
           u.rfind(L"data:", 0) == 0;
}

// Canonical form of a path: weakly canonical when the existing prefix allows
// it (reparse points, 8.3 names, casing), else the lexically normal path.
std::filesystem::path CanonicalPath(const std::filesystem::path& p) {
    std::error_code ec;
    std::filesystem::path c = std::filesystem::weakly_canonical(p, ec);
    return ec ? p.lexically_normal() : c;
}

// True when `file` lies inside `dir` (lexical comparison of the canonical
// forms; a file that is the directory itself or reaches it through ".." is
// not inside).
bool IsInsideDir(const std::filesystem::path& file, const std::filesystem::path& dir) {
    const std::filesystem::path rel = CanonicalPath(file).lexically_relative(CanonicalPath(dir));
    if (rel.empty() || rel.is_absolute() || rel == L".") return false;
    for (const auto& part : rel) {
        if (part == L"..") return false;
    }
    return true;
}

struct ScopedComInit {
    HRESULT hr;
    bool inited;
    ScopedComInit() : hr(CoInitializeEx(nullptr, COINIT_MULTITHREADED)), inited(SUCCEEDED(hr)) {}
    ~ScopedComInit() {
        if (inited) CoUninitialize();
    }
};

// Decodes a PNG (alpha preserved) into premultiplied BGRA at exactly w x h.
ErrorInfo DecodePngToPremultiplied(const std::vector<uint8_t>& png, uint32_t w, uint32_t h, std::vector<uint8_t>& outBgra) {
    outBgra.clear();
    ScopedComInit com;
    Microsoft::WRL::ComPtr<IWICImagingFactory> wic;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    if (FAILED(hr) || !wic) return ErrorInfo::Make(ErrorCode::RuntimeError, "创建 WIC 工厂失败：" + FormatHResult(hr), hr);
    Microsoft::WRL::ComPtr<IWICStream> stream;
    hr = wic->CreateStream(&stream);
    if (SUCCEEDED(hr)) hr = stream->InitializeFromMemory(const_cast<BYTE*>(png.data()), static_cast<DWORD>(png.size()));
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::RuntimeError, "初始化截图流失败：" + FormatHResult(hr), hr);
    Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
    hr = wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder);
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::RuntimeError, "解码截图 PNG 失败：" + FormatHResult(hr), hr);
    Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
    hr = decoder->GetFrame(0, &frame);
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::RuntimeError, "读取截图帧失败：" + FormatHResult(hr), hr);
    Microsoft::WRL::ComPtr<IWICBitmapSource> source = frame;
    UINT sw = 0, sh = 0;
    if (SUCCEEDED(frame->GetSize(&sw, &sh)) && (sw != w || sh != h)) {
        Microsoft::WRL::ComPtr<IWICBitmapScaler> scaler;
        hr = wic->CreateBitmapScaler(&scaler);
        if (SUCCEEDED(hr)) hr = scaler->Initialize(frame.Get(), w, h, WICBitmapInterpolationModeFant);
        if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::RuntimeError, "缩放截图失败：" + FormatHResult(hr), hr);
        source = scaler;
    }
    Microsoft::WRL::ComPtr<IWICFormatConverter> conv;
    hr = wic->CreateFormatConverter(&conv);
    if (SUCCEEDED(hr)) hr = conv->Initialize(source.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::RuntimeError, "转换截图像素格式失败：" + FormatHResult(hr), hr);
    outBgra.assign(static_cast<size_t>(w) * h * 4u, 0);
    hr = conv->CopyPixels(nullptr, w * 4u, static_cast<UINT>(outBgra.size()), outBgra.data());
    if (FAILED(hr)) {
        outBgra.clear();
        return ErrorInfo::Make(ErrorCode::RuntimeError, "读取截图像素失败：" + FormatHResult(hr), hr);
    }
    // straight -> premultiplied
    for (size_t i = 0; i < outBgra.size(); i += 4) {
        const uint32_t a = outBgra[i + 3];
        if (a == 255) continue;
        outBgra[i] = static_cast<uint8_t>((outBgra[i] * a + 127) / 255);
        outBgra[i + 1] = static_cast<uint8_t>((outBgra[i + 1] * a + 127) / 255);
        outBgra[i + 2] = static_cast<uint8_t>((outBgra[i + 2] * a + 127) / 255);
    }
    return ErrorInfo::Success();
}

// Per-frame document inputs (everything the loaded document depends on).
struct FrameInputs {
    std::string paramsJson;
    std::string cfgJson;
    std::string key;            // hash of template + params + cfg + edits (images hashed)
    JsonValue edits;            // full edits (image data URLs resolved)
    bool editsResolved = false; // edits JSON carries data URLs (needed at reload only)
};

JsonValue ParamsToJson(const std::map<std::string, std::string>& params) {
    JsonValue o = JsonValue::MakeObject();
    for (const auto& [k, v] : params) o[k] = JsonValue::MakeString(v);
    return o;
}

JsonValue ConfigToJson(const HtmlMotionRenderRequest& req) {
    JsonValue cfg = JsonValue::MakeObject();
    JsonValue slot = JsonValue::MakeObject();
    slot["show"] = JsonValue::MakeBool(req.showCameraSlot);
    slot["left"] = JsonValue::MakeNumber(req.cameraSlotRect.left);
    slot["top"] = JsonValue::MakeNumber(req.cameraSlotRect.top);
    slot["width"] = JsonValue::MakeNumber(req.cameraSlotRect.width);
    slot["height"] = JsonValue::MakeNumber(req.cameraSlotRect.height);
    slot["radius"] = JsonValue::MakeNumber(req.slotCornerRadius);
    slot["cameraAvailable"] = JsonValue::MakeBool(req.cameraAvailable);
    slot["editor"] = JsonValue::MakeBool(req.editorMode);
    cfg["cameraSlot"] = std::move(slot);
    return cfg;
}

// Edits as handed to window.mortalsc.applyEdits. `imageDataUrl` is resolved
// through the cache; the key uses the image hash instead of the data itself.
JsonValue BuildEditsJson(
    const HtmlMotionRenderRequest& req,
    const std::function<const std::string*(const std::string& imagePath)>& resolveImage,
    bool withImages,
    std::string* keyOut)
{
    JsonValue arr = JsonValue::MakeArray();
    for (const auto& e : req.edits) {
        JsonValue ev = JsonValue::MakeObject();
        ev["elementId"] = JsonValue::MakeString(e.elementId);
        if (e.hidden) ev["hidden"] = JsonValue::MakeBool(true);
        if (e.offsetX != 0.0) ev["offsetX"] = JsonValue::MakeNumber(e.offsetX);
        if (e.offsetY != 0.0) ev["offsetY"] = JsonValue::MakeNumber(e.offsetY);
        if (e.scale != 1.0) ev["scale"] = JsonValue::MakeNumber(e.scale);
        if (e.rotationDeg != 0.0) ev["rotationDeg"] = JsonValue::MakeNumber(e.rotationDeg);
        if (!e.color.empty()) ev["color"] = JsonValue::MakeString(e.color);
        if (e.fontWeight != 0) ev["fontWeight"] = JsonValue::MakeNumber(static_cast<double>(e.fontWeight));
        if (!e.imagePath.empty()) {
            const std::string* dataUrl = resolveImage(e.imagePath);
            if (dataUrl && !dataUrl->empty()) {
                if (withImages) {
                    ev["imageDataUrl"] = JsonValue::MakeString(*dataUrl);
                } else {
                    ev["imageDataUrl"] = JsonValue::MakeString("hash:" + Hex16(Fnv1a64(*dataUrl)));
                }
            }
        }
        arr.Push(std::move(ev));
    }
    if (keyOut) *keyOut += SerializeJson(arr, 0);
    return arr;
}

} // namespace

// ---------------------------------------------------------------------------
// Engine
// ---------------------------------------------------------------------------

#ifdef MORTALSC_WEBVIEW2
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Callback;

struct HtmlMotionEngine::Impl {
    // Status (avail / version / error / stats / thread handle) is read by UI
    // threads while a render may run for seconds, so it has its own
    // short-lived lock; `renderMutex` serializes RenderFrame callers.
    std::mutex renderMutex;
    mutable std::mutex statusMutex;
    Availability avail = Availability::Unknown;
    std::string version;
    std::string error;
    Stats stats{};
    std::atomic<HWND> hwnd{nullptr};

    // Everything below is owned by the engine thread.
    std::thread thread;
    std::atomic<bool> threadRunning{false}; // set before launch, cleared when ThreadMain ends
    std::atomic<DWORD> threadId{0};
    std::atomic<bool> shutdownRequested{false};
    std::mutex queueMutex;
    std::deque<std::function<void()>> tasks;
    bool busy = false;
    HINSTANCE instance = nullptr;
    ATOM wndClass = 0;
    ComPtr<ICoreWebView2Environment> env;
    ComPtr<ICoreWebView2Controller> controller;
    ComPtr<ICoreWebView2> web;
    bool controllerFailed = false;
    bool rafBroken = false;
    std::string udfSuffix;
    bool done = false;
    uint64_t gen = 0;
    HRESULT pendingHr = S_OK;
    std::string pendingResult;
    bool navDone = false;
    std::string navError;
    std::string docKey;
    std::string appliedParams;
    std::string appliedCfg;
    uint32_t curW = 0, curH = 0;
    std::map<std::string, std::pair<std::string, std::string>> imageCache; // path -> (dataUrl, fileStamp)

    void SetAvail(Availability a) {
        std::lock_guard<std::mutex> lock(statusMutex);
        avail = a;
    }
    void SetError(const std::string& msg) {
        std::lock_guard<std::mutex> lock(statusMutex);
        error = msg;
    }
    std::string Error() const {
        std::lock_guard<std::mutex> lock(statusMutex);
        return error;
    }
    void Count(uint64_t Stats::*field) {
        std::lock_guard<std::mutex> lock(statusMutex);
        ++(stats.*field);
    }

    static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        Impl* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (msg == WM_APP_TASK) {
            if (self) self->DrainTasks();
            return 0;
        }
        if (msg == WM_DESTROY) {
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(h, msg, wp, lp);
    }

    void Post(std::function<void()> task) {
        {
            std::lock_guard<std::mutex> lock(queueMutex);
            tasks.push_back(std::move(task));
        }
        if (hwnd.load()) PostMessageW(hwnd.load(), WM_APP_TASK, 0, 0);
    }

    void DrainTasks() {
        for (;;) {
            std::function<void()> task;
            {
                std::lock_guard<std::mutex> lock(queueMutex);
                if (busy || tasks.empty()) return;
                task = std::move(tasks.front());
                tasks.pop_front();
            }
            busy = true;
            task();
            busy = false;
            if (shutdownRequested.load()) return;
        }
    }

    void PumpMessages() {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                shutdownRequested = true;
                return;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    // Runs `start(gen)` (which must arrange `done = true` from a completion
    // handler delivered on this thread) and pumps messages until then. A
    // completion arriving late (after a timeout) carries an older generation
    // and is ignored, so it can never end the next wait prematurely.
    bool PumpUntil(const std::function<void(uint64_t)>& start, DWORD timeoutMs) {
        const uint64_t g = ++gen;
        done = false;
        pendingHr = S_OK;
        pendingResult.clear();
        start(g);
        if (done) return true;
        const ULONGLONG t0 = GetTickCount64();
        for (;;) {
            PumpMessages();
            if (done) return true;
            if (shutdownRequested.load()) return false;
            if (GetTickCount64() - t0 > timeoutMs) return false;
            MsgWaitForMultipleObjectsEx(0, nullptr, 5, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        }
    }

    bool EvaluateScript(const std::wstring& expression, bool awaitPromise, DWORD timeoutMs, std::string& resultJson) {
        JsonValue params = JsonValue::MakeObject();
        params["expression"] = JsonValue::MakeString(WideToUtf8Local(expression));
        params["awaitPromise"] = JsonValue::MakeBool(awaitPromise);
        params["returnByValue"] = JsonValue::MakeBool(true);
        params["userGesture"] = JsonValue::MakeBool(false);
        const std::wstring paramsJson = Utf8ToWide(SerializeJson(params, 0));
        const bool ok = PumpUntil([&](uint64_t g) {
            const HRESULT hr = web->CallDevToolsProtocolMethod(L"Runtime.evaluate", paramsJson.c_str(),
                Callback<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler>(
                    [this, g](HRESULT error, PCWSTR result) -> HRESULT {
                        if (g != gen) return S_OK;
                        pendingHr = error;
                        if (result) pendingResult = WideToUtf8Local(result);
                        done = true;
                        return S_OK;
                    }).Get());
            if (FAILED(hr)) {
                pendingHr = hr;
                done = true;
            }
        }, timeoutMs);
        resultJson = pendingResult;
        return ok && SUCCEEDED(pendingHr);
    }

    // Calls a DevTools method (no params) and returns its raw result JSON.
    bool DevToolsMethod(PCWSTR method, PCWSTR paramsJson, DWORD timeoutMs, std::string& resultJson) {
        const bool ok = PumpUntil([&](uint64_t g) {
            const HRESULT hr = web->CallDevToolsProtocolMethod(method, paramsJson,
                Callback<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler>(
                    [this, g](HRESULT error, PCWSTR result) -> HRESULT {
                        if (g != gen) return S_OK;
                        pendingHr = error;
                        if (result) pendingResult = WideToUtf8Local(result);
                        done = true;
                        return S_OK;
                    }).Get());
            if (FAILED(hr)) {
                pendingHr = hr;
                done = true;
            }
        }, timeoutMs);
        resultJson = pendingResult;
        return ok && SUCCEEDED(pendingHr);
    }

    bool WaitReady() {
        for (int i = 0; i < 200 && !shutdownRequested.load(); ++i) {
            std::string result;
            if (!EvaluateScript(L"!!(window.mortalsc && window.mortalsc.ready)", false, 2000, result)) return false;
            if (result.find("\"value\":true") != std::string::npos) return true;
            Sleep(25);
        }
        if (!shutdownRequested.load()) {
            // Diagnostics: which part of the document is missing (a template
            // script that threw leaves the runtime half-initialized).
            std::string diag;
            EvaluateScript(
                L"JSON.stringify({mortalsc: typeof window.mortalsc, template: typeof window.__mscTemplate, "
                L"ready: window.mortalsc ? typeof window.mortalsc.ready : null})",
                false, 2000, diag);
            SetError("模板文档未就绪（window.mortalsc 缺失或脚本异常" +
                     (diag.empty() ? std::string() : "：" + diag) + "）。");
        }
        return false;
    }

    bool CreateEnvironment(const std::wstring& udf) {
        ComPtr<ICoreWebView2EnvironmentOptions> options = Microsoft::WRL::Make<CoreWebView2EnvironmentOptions>();
        if (options) {
            options->put_AdditionalBrowserArguments(
                L"--disable-background-timer-throttling --disable-renderer-backgrounding "
                L"--disable-backgrounding-occluded-windows --disable-features=CalculateNativeWinOcclusion "
                L"--host-resolver-rules=\"MAP * ~NOTFOUND\" --no-first-run --disable-extensions --disable-sync "
                L"--disable-component-update --disable-default-apps --disable-breakpad --disable-session-crashed-bubble");
            options->put_Language(L"zh-CN");
        }
        const bool ok = PumpUntil([&](uint64_t g) {
            const HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(nullptr, udf.c_str(), options.Get(),
                Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
                    [this, g](HRESULT error, ICoreWebView2Environment* created) -> HRESULT {
                        if (g != gen) return S_OK;
                        pendingHr = error;
                        env = created;
                        done = true;
                        return S_OK;
                    }).Get());
            if (FAILED(hr)) {
                pendingHr = hr;
                done = true;
            }
        }, kEnvTimeoutMs);
        return ok && SUCCEEDED(pendingHr) && env;
    }

    bool EnsureController() {
        if (controller) return true;
        if (controllerFailed) return false;
        std::wstring udf = UserDataFolder(udfSuffix);
        HRESULT firstHr = S_OK;
        if (!CreateEnvironment(udf)) {
            firstHr = pendingHr;
            // The base folder may be in use by another instance of this
            // executable (parallel CLI / test runs) or carry incompatible
            // state: retry once with a per-process folder before giving up.
            if (firstHr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)) {
                controllerFailed = true;
                SetError("创建 WebView2 环境失败：" + FormatHResult(firstHr) + "（未检测到 WebView2 运行时）");
                return false;
            }
            udfSuffix = "-" + std::to_string(static_cast<unsigned long>(GetCurrentProcessId()));
            udf = UserDataFolder(udfSuffix);
            if (!CreateEnvironment(udf)) {
                controllerFailed = true;
                SetError("创建 WebView2 环境失败：" + FormatHResult(pendingHr) + "（用户数据目录：" + WideToUtf8Local(UserDataFolder(std::string())) + "）");
                return false;
            }
        }
        const bool ctrlOk = PumpUntil([&](uint64_t g) {
            const HRESULT hr = env->CreateCoreWebView2Controller(hwnd.load(),
                Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                    [this, g](HRESULT error, ICoreWebView2Controller* created) -> HRESULT {
                        if (g != gen) return S_OK;
                        pendingHr = error;
                        controller = created;
                        done = true;
                        return S_OK;
                    }).Get());
            if (FAILED(hr)) {
                pendingHr = hr;
                done = true;
            }
        }, kEnvTimeoutMs);
        if (!ctrlOk || FAILED(pendingHr) || !controller) {
            controllerFailed = true;
            SetError("创建 WebView2 控制器失败：" + FormatHResult(pendingHr));
            controller.Reset();
            env.Reset();
            return false;
        }
        if (FAILED(controller->get_CoreWebView2(&web)) || !web) {
            controllerFailed = true;
            SetError("获取 CoreWebView2 失败。");
            controller.Reset();
            env.Reset();
            return false;
        }
        controller->put_IsVisible(TRUE);
        controller->put_ZoomFactor(1.0);
        ComPtr<ICoreWebView2Controller2> c2;
        if (SUCCEEDED(controller.As(&c2))) {
            COREWEBVIEW2_COLOR transparent{};
            transparent.A = 0;
            c2->put_DefaultBackgroundColor(transparent);
        }
        ComPtr<ICoreWebView2Controller3> c3;
        if (SUCCEEDED(controller.As(&c3))) {
            c3->put_ShouldDetectMonitorScaleChanges(FALSE);
            c3->put_RasterizationScale(1.0);
        }
        ComPtr<ICoreWebView2Settings> settings;
        if (SUCCEEDED(web->get_Settings(&settings)) && settings) {
            settings->put_IsScriptEnabled(TRUE);
            settings->put_IsWebMessageEnabled(FALSE);
            settings->put_AreDefaultScriptDialogsEnabled(FALSE);
            settings->put_AreDevToolsEnabled(FALSE);
            settings->put_AreDefaultContextMenusEnabled(FALSE);
            settings->put_AreHostObjectsAllowed(FALSE);
            settings->put_IsStatusBarEnabled(FALSE);
            settings->put_IsZoomControlEnabled(FALSE);
            settings->put_IsBuiltInErrorPageEnabled(FALSE);
            ComPtr<ICoreWebView2Settings3> settings3;
            if (SUCCEEDED(settings.As(&settings3))) settings3->put_AreBrowserAcceleratorKeysEnabled(FALSE);
            ComPtr<ICoreWebView2Settings4> settings4;
            if (SUCCEEDED(settings.As(&settings4))) {
                settings4->put_IsPasswordAutosaveEnabled(FALSE);
                settings4->put_IsGeneralAutofillEnabled(FALSE);
            }
        }
        // No network: a white list of about:blank (the document) and inline
        // data: images; every other request gets an empty 403 response and
        // every other navigation is cancelled. Permissions, popups and
        // downloads are denied as well.
        web->AddWebResourceRequestedFilter(L"*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
        web->add_WebResourceRequested(Callback<ICoreWebView2WebResourceRequestedEventHandler>(
            [this](ICoreWebView2*, ICoreWebView2WebResourceRequestedEventArgs* e) -> HRESULT {
                if (!e) return S_OK;
                ComPtr<ICoreWebView2WebResourceRequest> req;
                if (SUCCEEDED(e->get_Request(&req)) && req) {
                    LPWSTR uri = nullptr;
                    if (SUCCEEDED(req->get_Uri(&uri)) && uri) {
                        const std::wstring u = uri;
                        CoTaskMemFree(uri);
                        if (!IsAllowedOfflineUri(u)) {
                            ComPtr<ICoreWebView2WebResourceResponse> blocked;
                            if (SUCCEEDED(env->CreateWebResourceResponse(nullptr, 403, L"Blocked", L"", &blocked)) && blocked) {
                                e->put_Response(blocked.Get());
                            }
                        }
                    }
                }
                return S_OK;
            }).Get(), nullptr);
        web->add_NavigationStarting(Callback<ICoreWebView2NavigationStartingEventHandler>(
            [](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* e) -> HRESULT {
                if (!e) return S_OK;
                LPWSTR uri = nullptr;
                if (SUCCEEDED(e->get_Uri(&uri)) && uri) {
                    const std::wstring u = uri;
                    CoTaskMemFree(uri);
                    if (!IsAllowedOfflineUri(u)) e->put_Cancel(TRUE);
                }
                return S_OK;
            }).Get(), nullptr);
        web->add_NewWindowRequested(Callback<ICoreWebView2NewWindowRequestedEventHandler>(
            [](ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* e) -> HRESULT {
                if (e) e->put_Handled(TRUE);
                return S_OK;
            }).Get(), nullptr);
        web->add_PermissionRequested(Callback<ICoreWebView2PermissionRequestedEventHandler>(
            [](ICoreWebView2*, ICoreWebView2PermissionRequestedEventArgs* e) -> HRESULT {
                if (e) e->put_State(COREWEBVIEW2_PERMISSION_STATE_DENY);
                return S_OK;
            }).Get(), nullptr);
        ComPtr<ICoreWebView2_4> web4;
        if (SUCCEEDED(web.As(&web4))) {
            web4->add_DownloadStarting(Callback<ICoreWebView2DownloadStartingEventHandler>(
                [](ICoreWebView2*, ICoreWebView2DownloadStartingEventArgs* e) -> HRESULT {
                    if (e) e->put_Cancel(TRUE);
                    return S_OK;
                }).Get(), nullptr);
        }
        web->add_NavigationCompleted(Callback<ICoreWebView2NavigationCompletedEventHandler>(
            [this](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* e) -> HRESULT {
                if (e) {
                    BOOL ok = FALSE;
                    e->get_IsSuccess(&ok);
                    if (!ok) {
                        COREWEBVIEW2_WEB_ERROR_STATUS status = COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN;
                        e->get_WebErrorStatus(&status);
                        navError = "模板页面导航失败（status " + std::to_string(static_cast<int>(status)) + "）。";
                    }
                }
                navDone = true;
                return S_OK;
            }).Get(), nullptr);
        // Transparent screenshots regardless of the host background.
        std::string ignored;
        DevToolsMethod(L"Emulation.setDefaultBackgroundColorOverride", L"{\"color\":{\"r\":0,\"g\":0,\"b\":0,\"a\":0}}", 5000, ignored);
        return true;
    }

    bool Resize(uint32_t w, uint32_t h) {
        if (curW == w && curH == h) return true;
        SetWindowPos(hwnd.load(), nullptr, 0, 0, static_cast<int>(w), static_cast<int>(h), SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        RECT bounds{0, 0, static_cast<LONG>(w), static_cast<LONG>(h)};
        if (FAILED(controller->put_Bounds(bounds))) return false;
        curW = w;
        curH = h;
        return true;
    }

    bool Navigate(const std::string& html) {
        navDone = false;
        navError.clear();
        const std::wstring wide = Utf8ToWide(html);
        const bool started = PumpUntil([&](uint64_t g) {
            (void)g;
            const HRESULT hr = web->NavigateToString(wide.c_str());
            if (FAILED(hr)) {
                pendingHr = hr;
                done = true;
            } else {
                done = true; // completion arrives through NavigationCompleted
            }
        }, kEnvTimeoutMs);
        if (!started || FAILED(pendingHr)) {
            SetError("加载模板文档失败：" + FormatHResult(pendingHr));
            return false;
        }
        // Pump until the NavigationCompleted handler fired, then until the
        // runtime reports ready (both on this thread).
        const ULONGLONG t0 = GetTickCount64();
        while (!navDone) {
            PumpMessages();
            if (shutdownRequested.load()) return false;
            if (!navError.empty() || GetTickCount64() - t0 > kEnvTimeoutMs) break;
            MsgWaitForMultipleObjectsEx(0, nullptr, 5, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        }
        if (!navError.empty() || !navDone) {
            SetError(navError.empty() ? "模板文档导航超时。" : navError);
            return false;
        }
        appliedParams.clear();
        appliedCfg.clear();
        if (!WaitReady()) {
            if (!shutdownRequested.load() && Error().empty()) SetError("模板文档未就绪（window.mortalsc 缺失）。");
            return false;
        }
        return true;
    }

    void ThreadMain() {
        threadId = GetCurrentThreadId();
        const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        instance = GetModuleHandleW(nullptr);
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &Impl::WndProc;
        wc.hInstance = instance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"MortalSC.HtmlMotionEngine";
        wndClass = RegisterClassExW(&wc);
        HWND w = CreateWindowExW(
            WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName, L"MortalSC HtmlMotion",
            WS_POPUP, -30000, -30000, 64, 64, nullptr, nullptr, instance, nullptr);
        hwnd = w;
        if (w) {
            SetWindowLongPtrW(w, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
            if (shutdownRequested.load()) PostMessageW(w, WM_CLOSE, 0, 0); // Shutdown() raced the start
            // Off-screen but shown: the controller reports IsVisible = TRUE and
            // the renderer is not throttled as an occluded window.
            ShowWindow(w, SW_SHOWNOACTIVATE);
            SetAvail(Availability::Available);
            PostMessageW(w, WM_APP_TASK, 0, 0);
        } else {
            SetError("创建离屏窗口失败：" + FormatHResult(HRESULT_FROM_WIN32(GetLastError())));
            SetAvail(Availability::Unavailable);
        }
        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (controller) controller->Close();
        controller.Reset();
        web.Reset();
        env.Reset();
        hwnd = nullptr;
        if (w) DestroyWindow(w);
        if (wndClass) UnregisterClassW(MAKEINTATOM(wndClass), instance);
        imageCache.clear();
        threadRunning = false;
        if (!udfSuffix.empty()) {
            // Per-process fallback folder: remove it so no residue is left.
            std::error_code ec;
            std::filesystem::remove_all(UserDataFolder(udfSuffix), ec);
        }
        if (SUCCEEDED(comHr)) CoUninitialize();
    }

    // Frame pipeline (defined below; both run on the engine thread).
    bool BuildFrameInputs(
        const HtmlMotionRenderRequest& req,
        bool resolveImages,
        FrameInputs& out,
        std::string* errorOut);
    ErrorInfo Render(
        const HtmlMotionRenderRequest& req,
        HtmlMotionBitmap& out,
        std::vector<HtmlMotionElementBox>* outLayout);
};
#else
// Fallback build (no WebView2 SDK on disk): nothing can start, so the engine reports
// Availability::RuntimeMissing exactly like an SDK build whose runtime is absent — the
// editor / CLI show the same guidance and every other feature stays unaffected.
struct HtmlMotionEngine::Impl {
    void SetError(const std::string& msg) {
        std::lock_guard<std::mutex> lock(statusMutex);
        error = msg;
    }
    std::string Error() const {
        std::lock_guard<std::mutex> lock(statusMutex);
        return error;
    }
    void Count(uint64_t Stats::*field) {
        std::lock_guard<std::mutex> lock(statusMutex);
        ++(stats.*field);
    }
    mutable std::mutex statusMutex;
    Availability avail = Availability::RuntimeMissing;
    std::string version;
    std::string error = "此构建未包含 WebView2 支持。";
    Stats stats{};
    std::atomic<HWND> hwnd{nullptr};
    std::atomic<bool> shutdownRequested{false};
};
#endif

HtmlMotionEngine& HtmlMotionEngine::Shared() noexcept {
    static HtmlMotionEngine engine;
    return engine;
}

HtmlMotionEngine::HtmlMotionEngine() : impl_(std::make_unique<Impl>()) {}
HtmlMotionEngine::~HtmlMotionEngine() { Shutdown(); }

std::string HtmlMotionEngine::MissingRuntimeGuidance() {
    return "未检测到 Microsoft Edge WebView2 运行时，HTML 动效（模板叠加 / 章节转场）暂不可用，其余功能不受影响。"
           "请从官方页面下载并安装 WebView2 Runtime（与系统 Edge 同源、免费）：" + std::string(kOfficialPage) +
           "。MortalSC 不会自动下载或安装任何组件。";
}

void HtmlMotionEngine::Shutdown() noexcept {
#ifdef MORTALSC_WEBVIEW2
    Impl& im = *impl_;
    std::thread thread;
    {
        std::lock_guard<std::mutex> lock(im.statusMutex);
        if (!im.thread.joinable()) return;
        im.shutdownRequested = true;
        thread = std::move(im.thread);
    }
    // Ask the engine thread to quit (controller teardown must happen there).
    // Wait for its window first: a Shutdown() right after Probe() must not race
    // the window creation, or the close request would be lost and join hang.
    for (int i = 0; i < 10000 && !im.hwnd.load() && im.threadRunning.load(); ++i) Sleep(1);
    if (HWND h = im.hwnd.load()) {
        PostMessageW(h, WM_CLOSE, 0, 0);
    } else if (DWORD tid = im.threadId.load(); tid != 0 && im.threadRunning.load()) {
        PostThreadMessageW(tid, WM_QUIT, 0, 0); // no window was created: end the loop directly
    }
    if (thread.joinable()) thread.join();
#else
    (void)impl_;
#endif
}

HtmlMotionEngine::Availability HtmlMotionEngine::Probe() {
#ifdef MORTALSC_WEBVIEW2
    Impl& im = *impl_;
    if (gDisabledForTest.load()) {
        // Test seam only: report "missing" without touching the cached probe
        // state, so re-enabling the seam restores the real availability
        // (whether that is a running engine or a genuinely absent runtime).
        return Availability::RuntimeMissing;
    }
    {
        std::lock_guard<std::mutex> lock(im.statusMutex);
        if (im.avail != Availability::Unknown) return im.avail;
    }
    // Cheap runtime check: no browser process is started for this call.
    LPWSTR versionInfo = nullptr;
    const HRESULT hr = GetAvailableCoreWebView2BrowserVersionString(nullptr, &versionInfo);
    if (FAILED(hr) || !versionInfo) {
        if (versionInfo) CoTaskMemFree(versionInfo);
        std::lock_guard<std::mutex> lock(im.statusMutex);
        im.version.clear();
        im.avail = Availability::RuntimeMissing;
        return im.avail;
    }
    std::lock_guard<std::mutex> lock(im.statusMutex);
    im.version = WideToUtf8Local(versionInfo);
    CoTaskMemFree(versionInfo);
    if (!im.thread.joinable() && !im.shutdownRequested.load()) {
        im.threadRunning = true;
    im.thread = std::thread([this] { impl_->ThreadMain(); });
    }
    // Availability::Available once the engine thread exists (the window is
    // created asynchronously; RenderFrame waits for it).
    im.avail = im.thread.joinable() ? Availability::Available : Availability::Unavailable;
    return im.avail;
#else
    // Fallback build: same answer as an SDK build without the runtime (also for the test seam).
    return Availability::RuntimeMissing;
#endif
}

HtmlMotionEngine::Availability HtmlMotionEngine::availability() const noexcept {
    if (gDisabledForTest.load()) return Availability::RuntimeMissing;
    std::lock_guard<std::mutex> lock(impl_->statusMutex);
    return impl_->avail;
}

void HtmlMotionEngine::SetDisabledForTest(bool disabled) noexcept {
    gDisabledForTest.store(disabled);
}

bool HtmlMotionEngine::IsDisabledForTest() noexcept {
    return gDisabledForTest.load();
}

std::string HtmlMotionEngine::runtimeVersion() const {
    if (gDisabledForTest.load()) return std::string();
    std::lock_guard<std::mutex> lock(impl_->statusMutex);
    return impl_->version;
}

std::string HtmlMotionEngine::lastError() const {
    return impl_->Error();
}

HtmlMotionEngine::Stats HtmlMotionEngine::stats() const noexcept {
    std::lock_guard<std::mutex> lock(impl_->statusMutex);
    return impl_->stats;
}

#ifdef MORTALSC_WEBVIEW2

// Resolves the frame inputs on the engine thread: params / cfg / edits JSON
// and the document key (image content enters the key as a hash through the
// engine's image cache; the full data URLs are only embedded at reload).
bool HtmlMotionEngine::Impl::BuildFrameInputs(
    const HtmlMotionRenderRequest& req,
    bool resolveImages,
    FrameInputs& out,
    std::string* errorOut)
{
    // Image slots must resolve to an existing file inside the package: a
    // missing file is a clear request error, never a silently empty
    // placeholder. The timeline validation already rejects paths that leave
    // the package; the engine re-checks the canonical path (reparse points,
    // 8.3 names, casing) so a direct caller cannot read outside it.
    const std::filesystem::path packageRoot = PathFromUtf8(req.packageDirUtf8);
    for (const auto& e : req.edits) {
        if (e.imagePath.empty()) continue;
        std::error_code ec;
        const std::filesystem::path p = packageRoot / PathFromUtf8(e.imagePath);
        if (req.packageDirUtf8.empty() || !std::filesystem::is_regular_file(p, ec) ||
            !IsInsideDir(p, packageRoot)) {
            if (errorOut) *errorOut = "图片不存在：" + e.imagePath;
            return false;
        }
    }
    out.paramsJson = SerializeJson(ParamsToJson(req.params), 0);
    out.cfgJson = SerializeJson(ConfigToJson(req), 0);
    std::string editsKey;
    out.edits = BuildEditsJson(
        req,
        [&](const std::string& imagePath) -> const std::string* {
            const std::filesystem::path p = PathFromUtf8(req.packageDirUtf8) / PathFromUtf8(imagePath);
            std::error_code ec;
            std::string stamp;
            if (std::filesystem::exists(p, ec)) {
                stamp = std::to_string(static_cast<unsigned long long>(std::filesystem::file_size(p, ec))) + ":" +
                    std::to_string(std::filesystem::last_write_time(p, ec).time_since_epoch().count());
            }
            auto& entry = imageCache[imagePath];
            if (entry.second != stamp || entry.first.empty()) {
                entry.first = stamp.empty() ? std::string() : ReadImageDataUrl(p);
                entry.second = stamp;
            }
            return &entry.first;
        },
        resolveImages,
        &editsKey);
    out.key = req.templateId + "|" + out.paramsJson + "|" + out.cfgJson + "|" + Hex16(Fnv1a64(editsKey));
    out.editsResolved = resolveImages;
    return true;
}

ErrorInfo HtmlMotionEngine::Impl::Render(
    const HtmlMotionRenderRequest& req,
    HtmlMotionBitmap& out,
    std::vector<HtmlMotionElementBox>* outLayout)
{
    if (!EnsureController()) {
        return ErrorInfo::Make(ErrorCode::RuntimeError, Error().empty() ? HtmlMotionEngine::MissingRuntimeGuidance() : Error());
    }
    if (!Resize(req.width, req.height)) {
        return ErrorInfo::Make(ErrorCode::RuntimeError, "调整 WebView2 视口失败。");
    }
    FrameInputs inputs;
    std::string inputError;
    if (!BuildFrameInputs(req, false, inputs, &inputError)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, inputError);
    }
    if (inputs.key != docKey) {
        // Document inputs changed: reload with the resolved image data.
        if (!BuildFrameInputs(req, true, inputs, &inputError)) {
            return ErrorInfo::Make(ErrorCode::InvalidArgument, inputError);
        }
        const std::string& html = HtmlMotionTemplateDocument(req.templateId);
        if (html.empty()) {
            return ErrorInfo::Make(ErrorCode::InvalidArgument, "未知的 HTML 动效模板：" + req.templateId);
        }
        if (!Navigate(html)) {
            docKey.clear();
            return ErrorInfo::Make(ErrorCode::RuntimeError, Error().empty() ? "加载模板文档失败。" : Error());
        }
        docKey = inputs.key;
        Count(&HtmlMotionEngine::Stats::documentLoads);
        std::string ignored;
        if (!EvaluateScript(Utf8ToWide("window.mortalsc.applyEdits(" + SerializeJson(inputs.edits, 0) + ")"), false, kFrameTimeoutMs, ignored) &&
            !ignored.empty()) {
            return ErrorInfo::Make(ErrorCode::RuntimeError, "应用元素编辑失败：" + ignored);
        }
    }
    // One evaluation: (changed) configure / params, seek(t), then two
    // animation frames so the compositor committed the new state before the
    // capture. Every template derives its state from t alone.
    std::string body = "var M=window.mortalsc;";
    if (appliedCfg != inputs.cfgJson) {
        body += "M.configure(" + inputs.cfgJson + ");";
        appliedCfg = inputs.cfgJson;
    }
    if (appliedParams != inputs.paramsJson) {
        body += "M.setParams(" + inputs.paramsJson + ");";
        appliedParams = inputs.paramsJson;
    }
    char tText[64];
    std::snprintf(tText, sizeof(tText), "%.6f", std::max(0.0, req.localSec));
    body += "M.seek(";
    body += tText;
    body += ");";
    if (outLayout) body += "return M.elementsLayout();";
    else body += "return true;";
    std::string resultJson;
    bool ok = false;
    if (!rafBroken) {
        const std::string expression = "(function(){var W=function(){var im=Array.prototype.slice.call(document.images);return Promise.all(im.map(function(i){try{return i.decode?i.decode().catch(function(){}):Promise.resolve();}catch(e){return Promise.resolve();}}));};return new Promise(function(r){requestAnimationFrame(function(){requestAnimationFrame(function(){W().then(function(){r((function(){" +
            body + "})());},function(){r((function(){" + body + "})());});});});});})()";
        ok = EvaluateScript(Utf8ToWide(expression), true, 2000, resultJson);
        if (!ok) rafBroken = true; // animation frames are not delivered: the capture forces the frame instead
    }
    if (!ok) {
        ok = EvaluateScript(Utf8ToWide("(function(){" + body + "})()"), false, kFrameTimeoutMs, resultJson);
        if (!ok) {
            return ErrorInfo::Make(ErrorCode::RuntimeError, "模板脚本执行失败：" + (Error().empty() ? resultJson : Error()));
        }
    }
    if (outLayout && !resultJson.empty()) {
        JsonValue parsed;
        std::string parseError;
        if (ParseJson(resultJson, parsed, &parseError) && parsed.IsObject()) {
            const JsonValue* ex = parsed.Find("exceptionDetails");
            if (ex && ex->IsObject()) {
                return ErrorInfo::Make(ErrorCode::RuntimeError, "模板脚本异常：" + SerializeJson(*ex, 0));
            }
            const JsonValue* res = parsed.Find("result");
            if (res && res->IsObject()) {
                const JsonValue* v = res->Find("value");
                if (v && v->IsString()) *outLayout = ParseHtmlMotionElementLayout(v->stringVal);
            }
        }
    }

    // Capture (PNG keeps the transparent background).
    std::string shotJson;
    if (!DevToolsMethod(L"Page.captureScreenshot", L"{\"format\":\"png\",\"captureBeyondViewport\":false,\"fromSurface\":true}", kFrameTimeoutMs, shotJson)) {
        return ErrorInfo::Make(ErrorCode::RuntimeError, "截图失败：" + FormatHResult(pendingHr));
    }
    std::string base64;
    {
        JsonValue shot;
        std::string shotError;
        if (ParseJson(shotJson, shot, &shotError) && shot.IsObject()) base64 = shot.GetString("data");
    }
    if (base64.empty()) {
        return ErrorInfo::Make(ErrorCode::RuntimeError, "截图结果为空。");
    }
    const std::vector<uint8_t> png = Base64Decode(base64);
    if (png.empty()) {
        return ErrorInfo::Make(ErrorCode::RuntimeError, "截图数据解码失败。");
    }
    const ErrorInfo dec = DecodePngToPremultiplied(png, req.width, req.height, out.bgra);
    if (!dec.Ok()) return dec;
    out.width = req.width;
    out.height = req.height;
    Count(&HtmlMotionEngine::Stats::framesRendered);
    return ErrorInfo::Success();
}

#endif

ErrorInfo HtmlMotionEngine::RenderFrame(
    const HtmlMotionRenderRequest& req,
    HtmlMotionBitmap& out,
    std::vector<HtmlMotionElementBox>* outLayout)
{
    out = HtmlMotionBitmap{};
    if (outLayout) outLayout->clear();
    if (req.width == 0 || req.height == 0 || req.width > 8192 || req.height > 8192) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "HTML 动效渲染尺寸无效。");
    }
    if (!IsValidHtmlMotionTemplateId(req.templateId)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "未知的 HTML 动效模板：" + req.templateId);
    }
    if (!std::isfinite(req.localSec)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "HTML 动效渲染时间无效。");
    }
#ifdef MORTALSC_WEBVIEW2
    Impl& im = *impl_;
    const Availability probed = Probe(); // takes the status lock only
    if (probed != Availability::Available) {
        const std::string message =
            probed == Availability::RuntimeMissing ? MissingRuntimeGuidance() : (im.Error().empty() ? std::string("HTML 动效引擎不可用。") : im.Error());
        im.SetError(message);
        im.Count(&HtmlMotionEngine::Stats::failures);
        return ErrorInfo::Make(ErrorCode::RuntimeError, message);
    }
    // Wait for the engine window (created on the engine thread at startup).
    for (int i = 0; i < 400 && !im.hwnd.load() && !im.shutdownRequested.load(); ++i) Sleep(5);
    if (!im.hwnd.load()) {
        im.SetAvail(Availability::Unavailable);
        im.SetError("HTML 动效引擎线程未就绪。");
        return ErrorInfo::Make(ErrorCode::RuntimeError, im.Error());
    }
    std::lock_guard<std::mutex> lock(im.renderMutex);
    if (im.shutdownRequested.load()) {
        return ErrorInfo::Make(ErrorCode::RuntimeError, "HTML 动效引擎已关闭。");
    }
    auto task = std::make_shared<std::packaged_task<ErrorInfo()>>([&im, &req, &out, outLayout] {
        return im.Render(req, out, outLayout);
    });
    auto future = task->get_future();
    im.Post([task] { (*task)(); });
    if (future.wait_for(std::chrono::seconds(180)) != std::future_status::ready) {
        im.Count(&HtmlMotionEngine::Stats::failures);
        return ErrorInfo::Make(ErrorCode::RuntimeError, "HTML 动效渲染超时。");
    }
    ErrorInfo err = future.get();
    if (!err.Ok()) {
        im.Count(&HtmlMotionEngine::Stats::failures);
        im.SetError(err.message);
    }
    return err;
#else
    // Fallback build: behaves like an SDK build whose runtime is missing (same guidance,
    // same error accounting; nothing is rendered or downloaded).
    (void)req;
    const std::string message = MissingRuntimeGuidance();
    impl_->SetError(message);
    impl_->Count(&HtmlMotionEngine::Stats::failures);
    return ErrorInfo::Make(ErrorCode::RuntimeError, message);
#endif
}

ErrorInfo HtmlMotionEngine::WritePngFile(const HtmlMotionBitmap& bitmap, const std::string& pathUtf8) {
    if (bitmap.width == 0 || bitmap.height == 0 || bitmap.bgra.size() != static_cast<size_t>(bitmap.width) * bitmap.height * 4u) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "PNG 输入位图为空。");
    }
    ScopedComInit com;
    const std::filesystem::path outPath = PathFromUtf8(pathUtf8);
    if (outPath.has_parent_path()) {
        const ErrorInfo dirErr = EnsureDirectoryExists(PathToUtf8(outPath.parent_path()));
        if (!dirErr.Ok()) return dirErr;
    }
    Microsoft::WRL::ComPtr<IWICImagingFactory> wic;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    if (FAILED(hr) || !wic) return ErrorInfo::Make(ErrorCode::RuntimeError, "创建 WIC 工厂失败：" + FormatHResult(hr), hr);
    Microsoft::WRL::ComPtr<IWICStream> stream;
    hr = wic->CreateStream(&stream);
    if (SUCCEEDED(hr)) hr = stream->InitializeFromFilename(outPath.wstring().c_str(), GENERIC_WRITE);
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::IoError, "打开 PNG 输出文件失败：" + FormatHResult(hr), hr);
    Microsoft::WRL::ComPtr<IWICBitmapEncoder> encoder;
    hr = wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::RuntimeError, "创建 PNG 编码器失败：" + FormatHResult(hr), hr);
    hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::RuntimeError, "初始化 PNG 编码器失败：" + FormatHResult(hr), hr);
    Microsoft::WRL::ComPtr<IWICBitmapFrameEncode> frame;
    hr = encoder->CreateNewFrame(&frame, nullptr);
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::RuntimeError, "创建 PNG 帧失败：" + FormatHResult(hr), hr);
    hr = frame->Initialize(nullptr);
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::RuntimeError, "初始化 PNG 帧失败：" + FormatHResult(hr), hr);
    hr = frame->SetSize(bitmap.width, bitmap.height);
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    hr = frame->SetPixelFormat(&fmt);
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::RuntimeError, "设置 PNG 像素格式失败：" + FormatHResult(hr), hr);
    // premultiplied -> straight alpha for the PNG container
    std::vector<uint8_t> straight(bitmap.bgra.size());
    for (size_t i = 0; i < bitmap.bgra.size(); i += 4) {
        const uint32_t a = bitmap.bgra[i + 3];
        if (a == 0 || a == 255) {
            straight[i] = bitmap.bgra[i];
            straight[i + 1] = bitmap.bgra[i + 1];
            straight[i + 2] = bitmap.bgra[i + 2];
        } else {
            straight[i] = static_cast<uint8_t>(std::min<uint32_t>(255, bitmap.bgra[i] * 255u / a));
            straight[i + 1] = static_cast<uint8_t>(std::min<uint32_t>(255, bitmap.bgra[i + 1] * 255u / a));
            straight[i + 2] = static_cast<uint8_t>(std::min<uint32_t>(255, bitmap.bgra[i + 2] * 255u / a));
        }
        straight[i + 3] = static_cast<uint8_t>(a);
    }
    const UINT stride = bitmap.width * 4u;
    hr = frame->WritePixels(bitmap.height, stride, static_cast<UINT>(straight.size()), straight.data());
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::IoError, "写入 PNG 像素失败：" + FormatHResult(hr), hr);
    hr = frame->Commit();
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::IoError, "提交 PNG 帧失败：" + FormatHResult(hr), hr);
    hr = encoder->Commit();
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::IoError, "提交 PNG 文件失败：" + FormatHResult(hr), hr);
    return ErrorInfo::Success();
}

std::vector<HtmlMotionElementBox> ParseHtmlMotionElementLayout(const std::string& json) {
    std::vector<HtmlMotionElementBox> out;
    JsonValue root;
    std::string error;
    if (!ParseJson(json, root, &error) || !root.IsArray()) return out;
    for (const auto& item : root.arrayVal) {
        if (!item.IsObject()) continue;
        HtmlMotionElementBox box;
        box.id = item.GetString("id");
        ParseMotionElementType(item.GetString("type"), box.type);
        box.hidden = item.GetBool("hidden", false);
        box.x = item.GetNumber("x");
        box.y = item.GetNumber("y");
        box.w = item.GetNumber("w");
        box.h = item.GetNumber("h");
        out.push_back(std::move(box));
    }
    return out;
}

HtmlMotionRenderRequest MakeHtmlMotionRenderRequest(
    const HtmlMotionClipData& data,
    double localSec,
    uint32_t width,
    uint32_t height,
    bool cameraAvailable,
    bool editorMode,
    const std::string& packageDirUtf8)
{
    HtmlMotionRenderRequest req;
    req.templateId = data.templateId;
    if (const HtmlMotionTemplateInfo* tpl = FindHtmlMotionTemplate(data.templateId)) {
        req.params = ResolveHtmlMotionParams(data, *tpl);
    }
    req.edits = data.edits;
    req.localSec = localSec;
    req.width = width;
    req.height = height;
    req.showCameraSlot = data.showCameraSlot;
    req.cameraSlotRect = data.cameraSlotRect;
    req.slotCornerRadius = data.slotCornerRadius;
    req.cameraAvailable = cameraAvailable;
    req.editorMode = editorMode;
    req.packageDirUtf8 = packageDirUtf8;
    return req;
}

} // namespace mortalsc
