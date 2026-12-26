#include "pch.h"
#include "App.xaml.h"
#include "MainWindow.xaml.h"
#include "TrayIconManager.h"
#include "mortalsc/logger.h"

using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;

namespace winrt::MortalSC::implementation
{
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
    }

    void App::OnLaunched(LaunchActivatedEventArgs const&)
    {
        const std::wstring cmdLine = GetCommandLineW();
        const bool isAutomationSmoke =
            (cmdLine.find(L"--smoke-test") != std::wstring::npos) ||
            (cmdLine.find(L"--smoke-exit") != std::wstring::npos) ||
            (cmdLine.find(L"--smoke-record") != std::wstring::npos) ||
            (cmdLine.find(L"--smoke-library") != std::wstring::npos) ||
            (cmdLine.find(L"--smoke-overlay") != std::wstring::npos);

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

        mortalsc::InitLogger();
        mortalsc::LogInfo("MortalSC application starting.");

        window = make<MainWindow>();
        window.Activate();
    }
}
