#pragma once
#ifndef DISABLE_XAML_GENERATED_MAIN
#define DISABLE_XAML_GENERATED_MAIN
#endif
#include "App.xaml.g.h"
#include <string>

namespace winrt::MortalSC::implementation
{
    struct App : AppT<App>
    {
        App();
        ~App();
        void OnLaunched(Microsoft::UI::Xaml::LaunchActivatedEventArgs const&);

        static void SetExitCode(int code) noexcept;
        static int GetExitCode() noexcept;

    private:
        winrt::Microsoft::UI::Xaml::Window window{ nullptr };
        bool m_ownsSingleInstance{ false };
        // Temporary profile root created for an isolated automation smoke run
        // (empty when MORTALSC_PROFILE_ROOT was supplied by the caller).
        std::wstring m_tempSmokeProfileRoot;
    };
}
