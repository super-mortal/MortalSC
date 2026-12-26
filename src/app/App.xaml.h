#pragma once
#include "App.xaml.g.h"

namespace winrt::MortalSC::implementation
{
    struct App : AppT<App>
    {
        App();
        ~App();
        void OnLaunched(Microsoft::UI::Xaml::LaunchActivatedEventArgs const&);

    private:
        winrt::Microsoft::UI::Xaml::Window window{ nullptr };
        bool m_ownsSingleInstance{ false };
    };
}
