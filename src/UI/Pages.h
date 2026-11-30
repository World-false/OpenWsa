#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>

namespace OpenWsaSettings::Backend
{
    class IWsaBackend;
    struct InstalledAppInfo;
}

namespace OpenWsaSettings::UI
{
    struct SearchEntry;

    struct SystemPageControls
    {
        winrt::Microsoft::UI::Xaml::Controls::HyperlinkButton FilesLink{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::ComboBox LanguageCombo{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::Button ShutdownButton{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::StackPanel ShutdownNoticePanel{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::Button ResetExternalButton{ nullptr };
    };

    struct WidgetPageControls
    {
        winrt::Microsoft::UI::Xaml::Controls::ToggleSwitch WidgetEnabledToggle{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::ToggleSwitch WidgetAutoStartToggle{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::ComboBox WidgetModeCombo{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::Slider WidgetBlurSlider{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::TextBlock WidgetBlurValueText{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::ComboBox WidgetColsCombo{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::ComboBox WidgetRowsCombo{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::TextBlock WidgetGridDescText{ nullptr };
    };

    struct HomePageControls
    {
        winrt::Microsoft::UI::Xaml::Controls::TextBlock BrandTitleText{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::TextBox SearchBox{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::Button SearchClearButton{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::Border SearchResultsPopup{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::StackPanel SearchResultsList{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::Control FocusSink{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::Grid DockedSubBox{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::Canvas DockedTabCanvas{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::Border DockedContentSurface{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::Grid DockedContentHost{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::Border DockDropOverlay{ nullptr };
    };

    struct AppsPageControls
    {
        winrt::Microsoft::UI::Xaml::Controls::Grid HeaderGrid{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::TextBlock PageTitleText{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::ScrollViewer PageScrollViewer{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::TextBlock CountText{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::Button RefreshButton{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::StackPanel ListPanel{ nullptr };
        std::shared_ptr<std::unordered_map<std::wstring, winrt::Microsoft::UI::Xaml::FrameworkElement>> AppElementMap;
    };

    struct AdvancedPageControls
    {
        // Developer mode / ADB.
        winrt::Microsoft::UI::Xaml::Controls::Expander DeveloperExpander{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::TextBlock DeveloperSummaryText{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::ToggleSwitch DeveloperModeToggle{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::ToggleSwitch AdbDebugToggle{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::Grid AdbDebugItem{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::TextBlock DeveloperDisclaimer{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::HyperlinkButton ManageDevLink{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::HyperlinkButton CopyAdbLink{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::TextBlock CopyAdbSep{ nullptr };

        // Memory and performance.
        winrt::Microsoft::UI::Xaml::Controls::Expander MemoryExpander{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::TextBlock MemorySummaryText{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::RadioButton MemoryAsNeeded{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::RadioButton MemoryPartiallyRunning{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::RadioButton MemoryContinuous{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::ComboBox MemoryCombo{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::TextBox CustomMemoryBox{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::ComboBox CustomMemoryUnitCombo{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::TextBlock CustomMemoryDesc{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::Button CustomMemoryApply{ nullptr };
        std::vector<uint64_t> MemoryPresetBytes;
        uint64_t TotalPhysicalMB{ 12288 };

        // Graphics.
        winrt::Microsoft::UI::Xaml::Controls::Expander GraphicsExpander{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::RadioButton GraphicsHighPerformance{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::TextBlock GpuHighPerfDesc{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::RadioButton GraphicsPowerSaving{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::TextBlock GpuPowerSavingDesc{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::RadioButton GraphicsSpecificGpu{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::ComboBox GpuCombo{ nullptr };

        // Window focus.
        winrt::Microsoft::UI::Xaml::Controls::Expander FocusExpander{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::RadioButton FocusCooperative{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::RadioButton FocusIndependent{ nullptr };

        // Experimental.
        winrt::Microsoft::UI::Xaml::Controls::Expander ExperimentalExpander{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::ToggleSwitch LocalNetworkToggle{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::ToggleSwitch LocationSyncToggle{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::ComboBox VulkanCombo{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::ToggleSwitch UserFolderSharingToggle{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::HyperlinkButton SharedFolderLink{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::TextBlock SharedFolderPathText{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::Button ChangeFolderButton{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::Button ResetFolderButton{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::HyperlinkButton DataStorageLink{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::TextBlock DataStoragePathText{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::Button ChangeDataDirButton{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::Button ResetDataDirButton{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::TextBlock DataStorageStatusText{ nullptr };
    };

    winrt::Microsoft::UI::Xaml::UIElement BuildSystemPage(
        SystemPageControls* outControls = nullptr,
        std::vector<SearchEntry>* outSearch = nullptr);
    winrt::Microsoft::UI::Xaml::UIElement BuildWidgetPage(
        WidgetPageControls* outControls = nullptr,
        std::vector<SearchEntry>* outSearch = nullptr);
    winrt::Microsoft::UI::Xaml::UIElement BuildHomePage(HomePageControls* outControls = nullptr);
    winrt::Microsoft::UI::Xaml::UIElement BuildAppsPage(AppsPageControls* outControls = nullptr);
    void PopulateAppsList(
        AppsPageControls const& controls,
        std::vector<OpenWsaSettings::Backend::InstalledAppInfo> const& apps,
        bool bridgeConnected,
        std::shared_ptr<OpenWsaSettings::Backend::IWsaBackend> const& backend);
    winrt::Microsoft::UI::Xaml::UIElement BuildAdvancedPage(
        AdvancedPageControls* outControls = nullptr,
        std::vector<SearchEntry>* outSearch = nullptr);
    struct AboutPageControls
    {
        winrt::Microsoft::UI::Xaml::Controls::Image BrandLogoImage{ nullptr };
    };

    winrt::Microsoft::UI::Xaml::UIElement BuildAboutPage(
        AboutPageControls* outControls = nullptr,
        std::vector<SearchEntry>* outSearch = nullptr);
}
