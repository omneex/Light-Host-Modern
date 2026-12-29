#include "pch.h"
#include "LightHostVersion.h"
#include "SettingsPageView.xaml.h"
#include "SettingsPageView.g.cpp"
#include "MainWindow.xaml.h"

namespace winrt::LightHostModernWinUI::implementation
{
SettingsPageView::SettingsPageView()
{
    InitializeComponent();
    AboutVersionText().Text(L"v" LIGHTHOST_VERSION_WIDE);
}

void SettingsPageView::OriginalRepositoryButton_Click(winrt::Windows::Foundation::IInspectable const& arg0, Microsoft::UI::Xaml::RoutedEventArgs const& arg1)
{
    if (auto target = owner.get())
        winrt::get_self<MainWindow>(target.as<winrt::LightHostModernWinUI::MainWindow>())->OriginalRepositoryButton_Click(arg0, arg1);
}

void SettingsPageView::PreferredDeviceButton_Click(winrt::Windows::Foundation::IInspectable const& arg0, Microsoft::UI::Xaml::RoutedEventArgs const& arg1)
{
    if (auto target = owner.get())
        winrt::get_self<MainWindow>(target.as<winrt::LightHostModernWinUI::MainWindow>())->PreferredDeviceButton_Click(arg0, arg1);
}

void SettingsPageView::RepositoryButton_Click(winrt::Windows::Foundation::IInspectable const& arg0, Microsoft::UI::Xaml::RoutedEventArgs const& arg1)
{
    if (auto target = owner.get())
        winrt::get_self<MainWindow>(target.as<winrt::LightHostModernWinUI::MainWindow>())->RepositoryButton_Click(arg0, arg1);
}
}
