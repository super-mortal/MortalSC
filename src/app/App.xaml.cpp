#include "pch.h"
#include "App.xaml.h"
#include "MainWindow.xaml.h"
#include "TrayIconManager.h"
#include "mortalsc/app_paths.h"
#include "mortalsc/logger.h"

#include <atomic>
#include <filesystem>

using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;

namespace winrt::MortalSC::implementation
{
    namespace
    {
        // Automation smoke modes must never write logs/config into the real
        // user profile. Unless the caller already supplied MORTALSC_PROFILE_ROOT
        // (e.g. scripts/test.ps1), point the profile root at a per-process temp
        // directory and remember it so ~App() can clean it up.
        std::wstring PrepareSmokeProfileIsolation()
        {
            wchar_t existing[2]{};
            if (GetEnvironmentVariableW(L"MORTALSC_PROFILE_ROOT", existing, 2) > 0)
            {
                return {};
            }

            std::error_code ec;
            std::filesystem::path tempRoot;
            const std::filesystem::path tempBase = std::filesystem::temp_directory_path(ec);
            if (!ec && !tempBase.empty())
            {
                tempRoot = tempBase /
                    (L"mortalsc_smoke_profile_" + std::to_wstring(GetCurrentProcessId()));
            }

            if (!tempRoot.empty())
            {
                ec.clear();
                std::filesystem::create_directories(tempRoot, ec);
                if (!ec &&
                    SetEnvironmentVariableW(L"MORTALSC_PROFILE_ROOT", tempRoot.c_str()))
                {
                    return tempRoot.wstring();
                }
                // Best-effort cleanup of the directory we just created, then use
                // an explicit temp logs directory below.
                std::filesystem::remove_all(tempRoot, ec);
            }

            // Fallback without the environment override: initialize the logger
            // directly under a temp directory so the real profile stays untouched.
            if (!tempRoot.empty())
            {
                const auto logsDir = tempRoot / L".mortalsc" / L"logs";
                std::filesystem::create_directories(logsDir, ec);
                mortalsc::InitLogger(mortalsc::PathToUtf8(logsDir));
                return tempRoot.wstring();
            }
            const auto fallbackDir = tempBase /
                (L"mortalsc_smoke_logs_" + std::to_wstring(GetCurrentProcessId()));
            std::filesystem::create_directories(fallbackDir, ec);
            mortalsc::InitLogger(mortalsc::PathToUtf8(fallbackDir));
            return fallbackDir.wstring();
        }
    }

    App::App()
    {
        UnhandledException([](IInspectable const&, UnhandledExceptionEventArgs const& e)
        {
            mortalsc::LogError("Unhandled WinUI exception occurred.");
#if defined _DEBUG && !defined DISABLE_XAML_GENERATED_BREAK_ON_UNHANDLED_EXCEPTION
            if (IsDebuggerPresent())
            {
                __debugbreak();
            }
#endif
            e.Handled(false);
        });
    }

    App::~App()
    {
        if (m_ownsSingleInstance)
        {
            mortalsc::ui::TrayIconManager::ReleaseSingleInstance();
            m_ownsSingleInstance = false;
        }
        if (!m_tempSmokeProfileRoot.empty())
        {
            // Release the window before deleting its isolated profile directory.
            window = nullptr;
            std::error_code ec;
            std::filesystem::remove_all(m_tempSmokeProfileRoot, ec);
            m_tempSmokeProfileRoot.clear();
        }
    }

    void App::OnLaunched(LaunchActivatedEventArgs const&)
    {
        const std::wstring cmdLine = GetCommandLineW();
        const bool isAutomationSmoke =
            (cmdLine.find(L"--smoke-test") != std::wstring::npos) ||
            (cmdLine.find(L"--smoke-exit") != std::wstring::npos) ||
            (cmdLine.find(L"--smoke-record") != std::wstring::npos) ||
            (cmdLine.find(L"--smoke-library") != std::wstring::npos) ||
            (cmdLine.find(L"--smoke-overlay") != std::wstring::npos) ||
            (cmdLine.find(L"--smoke-v06") != std::wstring::npos) ||
            (cmdLine.find(L"--smoke-v07") != std::wstring::npos) ||
            (cmdLine.find(L"--smoke-v08") != std::wstring::npos) ||
            (cmdLine.find(L"--smoke-v09") != std::wstring::npos) ||
            (cmdLine.find(L"--smoke-v10") != std::wstring::npos) ||
            (cmdLine.find(L"--smoke-v11") != std::wstring::npos) ||
            (cmdLine.find(L"--smoke-v12") != std::wstring::npos) ||
            (cmdLine.find(L"--smoke-v13") != std::wstring::npos) ||
            (cmdLine.find(L"--smoke-v14") != std::wstring::npos) ||
            (cmdLine.find(L"--smoke-v15") != std::wstring::npos) ||
            (cmdLine.find(L"--smoke-v16") != std::wstring::npos);

        if (!isAutomationSmoke)
        {
            if (!mortalsc::ui::TrayIconManager::AcquireSingleInstanceOrWakeExisting())
            {
                // Existing MortalSC instance has been awakened; exit cleanly.
                Exit();
                return;
            }
            m_ownsSingleInstance = true;
        }

        if (isAutomationSmoke)
        {
            m_tempSmokeProfileRoot = PrepareSmokeProfileIsolation();
            if (mortalsc::GetCurrentLogFilePathUtf8().empty())
            {
                mortalsc::InitLogger();
            }
        }
        else
        {
            mortalsc::InitLogger();
        }
        mortalsc::LogInfo("MortalSC application starting.");

        window = make<MainWindow>();
        window.Activate();
        // v0.16 `--minimized` (autostart): stay resident in the tray instead of popping up.
        if (auto mainWin = window.try_as<winrt::MortalSC::MainWindow>())
        {
            if (auto* main = get_self<MainWindow>(mainWin); main && main->StartMinimizedRequested())
            {
                main->StartMinimizedToTray();
            }
        }
    }

    namespace
    {
        std::atomic<int> g_processExitCode{ 0 };
    }

    void App::SetExitCode(int code) noexcept
    {
        g_processExitCode.store(code);
    }

    int App::GetExitCode() noexcept
    {
        return g_processExitCode.load();
    }
}

int __stdcall wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
    winrt::init_apartment(winrt::apartment_type::single_threaded);
    ::winrt::Microsoft::UI::Xaml::Application::Start(
        [](auto&&)
        {
            ::winrt::make<::winrt::MortalSC::implementation::App>();
        });

    return ::winrt::MortalSC::implementation::App::GetExitCode();
}
