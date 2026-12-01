// OpenWsaRecovery.exe — Direct2D + DirectWrite AOSP / Pixel Tensor Spec Bootloader,
// Android Recovery (minui), Userspace fastbootd, and AVB 2.0 Verification UI.
// Zero GDI blur, zero cartoon robot, pure #000000 OLED aesthetic with exact AOSP colors.

#include "../Common/BootloaderState.h"
#include "../Common/OpenWsaBrandIcon.h"
#include "../Common/OpenWsaPackagePaths.h"
#include "../Common/RomFlasher.h"
#include "RecoveryNetServer.h"

#include <Windows.h>
#include <windowsx.h>
#include <commdlg.h>
#include <d2d1.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "shell32.lib")

using namespace openwsa::boot;
using Microsoft::WRL::ComPtr;

namespace {

constexpr UINT kMsgWorkerUpdate = WM_APP + 10;
constexpr UINT kMsgWorkerDone = WM_APP + 11;
constexpr UINT kMsgAutoClose = WM_APP + 12;
constexpr UINT kMsgNetAction = WM_APP + 13; // wParam: 1=reboot-sys, 2=bootloader, 3=recovery, 4=fastbootd

constexpr float kLogicalW = 860.0f;
constexpr float kLogicalH = 620.0f;

// Exact official AOSP bootable/recovery/screen_ui.cpp RGBA palette!
inline D2D1_COLOR_F RgbF(uint8_t r, uint8_t g, uint8_t b, float a = 1.0f) noexcept {
    return D2D1::ColorF(r / 255.0f, g / 255.0f, b / 255.0f, a);
}
const D2D1_COLOR_F kColBlack       = RgbF(0, 0, 0);
const D2D1_COLOR_F kColWhite       = RgbF(255, 255, 255);
const D2D1_COLOR_F kColMuted       = RgbF(138, 146, 156);
const D2D1_COLOR_F kColDivider     = RgbF(42, 46, 54);
// AOSP Recovery exact constants:
const D2D1_COLOR_F kColAospHeader  = RgbF(247, 0, 6);     // #F70006 HEADER
const D2D1_COLOR_F kColAospInfo    = RgbF(249, 194, 0);   // #F9C200 INFO
const D2D1_COLOR_F kColAospMenu    = RgbF(0, 106, 157);   // #006A9D MENU & MENU_SEL_BG
const D2D1_COLOR_F kColAospLog     = RgbF(196, 196, 196); // #C4C4C4 LOG
// Google Pixel Fastboot / AVB 2.0 constants:
const D2D1_COLOR_F kColPixelGreen  = RgbF(52, 168, 83);   // #34A853 START / locked
const D2D1_COLOR_F kColPixelOrange = RgbF(251, 188, 4);   // #FBBC04 Restart bootloader / AVB Orange
const D2D1_COLOR_F kColPixelRed    = RgbF(234, 67, 53);   // #EA4335 Recovery / Power off / unlocked / AVB Red
const D2D1_COLOR_F kColPixelBlue   = RgbF(66, 133, 244);  // #4285F4 fastbootd

enum class ScreenMode {
    Bootloader,     // Pixel 6-10 Tensor Fastboot Mode (top-right single box + clean telemetry)
    Recovery,       // AOSP Android Recovery (exact #F70006 / #006A9D / #F9C200 / #C4C4C4)
    Fastbootd,      // Android 14/15 Userspace fastbootd (flashing / stock restore / unlock-lock)
    ConfirmWipe,    // AOSP Recovery Wipe data/factory reset secondary screen
    ConfirmUnlock,  // AOSP/Pixel Bootloader Unlock or Lock warning screen (CDD mandatory wipe)
    AvbRed,         // Google AVB 2.0 Red State (corrupt / locked hash mismatch)
    AutoWipe,       // Visible auto-wipe triggered by Android Settings BCB or OpenWsaSettings
    ViewLogs,       // Scrollable real recovery / service / client log viewer
};

enum class ActionId {
    None = 0,
    RebootSystem,
    RestartBootloader,
    EnterRecovery,
    EnterFastbootd,
    PowerOff,
    ApplyUpdateLocal,
    RollbackLastUpdate,
    WipeDataPrompt,
    WipeDataExecute,
    WipeDataCancel,
    ViewLogs,
    FlashRomZip,
    FlashBootImg,
    FlashSystemImg,
    FlashVendorImg,
    FlashProductImg,
    FlashSystemExtImg,
    RestoreStockBoot,
    ToggleLockPrompt,
    ToggleLockExecute,
    ToggleLockCancel,
    ReturnFromLogs,
};

struct MenuItem {
    std::wstring label;
    ActionId action = ActionId::None;
    D2D1_COLOR_F accent = kColPixelGreen;
};

struct HitZone {
    D2D1_RECT_F rect{};
    int index = -1;
    int special = 0; // 1=prev arrow, 2=next arrow, 3=confirm box
};

struct AppState {
    HWND hwnd = nullptr;
    HICON hIconSmall = nullptr;
    HICON hIconBig = nullptr;
    ScreenMode mode = ScreenMode::Bootloader;
    ScreenMode returnMode = ScreenMode::Recovery;
    std::wstring enterReason = L"reboot bootloader";
    std::wstring wsaDir = L"D:\\WSABuilds\\WSA";

    BootloaderState blState{};
    BootImageInfo bootInfo{};
    bool bootInfoValid = false;

    std::vector<MenuItem> items;
    int selected = 0;
    int hovered = -1;
    std::vector<HitZone> hitZones;

    // Background async task state (wipe / flash / unlock)
    std::atomic<bool> busy{false};
    std::atomic<float> progress{0.0f};
    std::wstring busyHeadline;

    // Live console log lines (mutex protected for worker thread)
    std::mutex logMutex;
    std::vector<std::wstring> logs;

    // Log viewer lines & scroll offset
    std::vector<std::wstring> viewerLines;
    int viewerScroll = 0;

    // Direct2D / DirectWrite resources
    ComPtr<ID2D1Factory> d2dFactory;
    ComPtr<IDWriteFactory> dwriteFactory;
    ComPtr<ID2D1HwndRenderTarget> rt;
    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<IDWriteTextFormat> fmtHeader;      // 17pt Bold Consolas (AOSP Recovery header)
    ComPtr<IDWriteTextFormat> fmtMenu;        // 15pt SemiBold Consolas (AOSP Recovery rows)
    ComPtr<IDWriteTextFormat> fmtMono;        // 13pt Consolas (telemetry / logs)
    ComPtr<IDWriteTextFormat> fmtMonoSmall;   // 11.5pt Consolas (footer / log viewer)
    ComPtr<IDWriteTextFormat> fmtFastbootBox; // 21pt Bold Segoe UI (Pixel top-right box)
    ComPtr<IDWriteTextFormat> fmtTitleBig;    // 24pt Bold Segoe UI (Fastboot Mode / AVB title)
    ComPtr<IDWriteTextFormat> fmtBody;        // 14pt Segoe UI (warnings)
};

AppState g_app;
openwsa::recovery::RecoveryNetServer g_netServer;

void AppendLog(const std::wstring& line) {
    {
        std::lock_guard<std::mutex> lock(g_app.logMutex);
        g_app.logs.push_back(line);
        if (g_app.logs.size() > 120) {
            g_app.logs.erase(g_app.logs.begin());
        }
    }
    if (g_app.hwnd) {
        PostMessageW(g_app.hwnd, kMsgWorkerUpdate, 0, 0);
    }
}

std::wstring ResolveWsaDir() {
    wchar_t exePath[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) > 0) {
        std::error_code ec;
        std::filesystem::path p(exePath);
        auto dir = p.parent_path();
        if (std::filesystem::exists(dir / L"boot.vhdx", ec) || std::filesystem::exists(dir / L"WsaClient", ec)) {
            return dir.wstring();
        }
        if (dir.has_parent_path() && std::filesystem::exists(dir.parent_path() / L"boot.vhdx", ec)) {
            return dir.parent_path().wstring();
        }
    }
    return L"D:\\WSABuilds\\WSA";
}

std::wstring ResolveLocalCacheDir() {
    const std::wstring customDir = openwsa::common::ReadCustomDataStorageDir();
    if (!customDir.empty()) {
        std::error_code customEc;
        if (std::filesystem::exists(std::filesystem::path(customDir), customEc) && !customEc) {
            return customDir;
        }
    }
    const std::filesystem::path defaultDir = openwsa::common::ResolveDefaultLocalCacheDir();
    if (!defaultDir.empty()) {
        std::error_code defEc;
        if (std::filesystem::exists(defaultDir / L"userdata.vhdx", defEc) ||
            std::filesystem::exists(defaultDir / L"userdata.2.vhdx", defEc) ||
            std::filesystem::exists(defaultDir, defEc)) {
            return defaultDir.wstring();
        }
    }
    wchar_t localAppData[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH) > 0) {
        const std::filesystem::path pkgRoot = std::filesystem::path(localAppData) / L"Packages";
        std::error_code ec;
        if (std::filesystem::exists(pkgRoot, ec)) {
            for (const auto& entry : std::filesystem::directory_iterator(pkgRoot, ec)) {
                const std::wstring name = entry.path().filename().wstring();
                if (name.rfind(L"OpenWsa.AndroidSubsystem_", 0) == 0 ||
                    name.rfind(L"MicrosoftCorporationII.WindowsSubsystemForAndroid_", 0) == 0) {
                    const auto lc = entry.path() / L"LocalCache";
                    if (std::filesystem::exists(lc / L"userdata.vhdx", ec) ||
                        std::filesystem::exists(lc / L"userdata.2.vhdx", ec)) {
                        return lc.wstring();
                    }
                }
            }
            for (const auto& entry : std::filesystem::directory_iterator(pkgRoot, ec)) {
                const std::wstring name = entry.path().filename().wstring();
                if (name.rfind(L"OpenWsa.AndroidSubsystem_", 0) == 0) {
                    return (entry.path() / L"LocalCache").wstring();
                }
            }
        }
    }
    return {};
}

bool IsProcessRunningByName(const wchar_t* exeName) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool found = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, exeName) == 0) {
                found = true;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

// Hardened graceful VM shutdown: sends WsaClient /shutdown and waits until vmmemWSA
// genuinely terminates so VHDX handles are 100% released before Wipe or Flash!
bool ShutdownWsaAndWaitVmExit(int maxWaitMs = 15000) {
    const bool vmUp = IsProcessRunningByName(L"vmmemWSA") ||
                      IsProcessRunningByName(L"OpenWsaDeviceHost.exe") ||
                      IsProcessRunningByName(L"WsaClient.exe");
    if (!vmUp) {
        return true;
    }

    AppendLog(L"Stopping running OpenWSA VM...");
    const std::filesystem::path clientExe = std::filesystem::path(g_app.wsaDir) / L"WsaClient" / L"WsaClient.exe";
    std::error_code ec;
    if (std::filesystem::exists(clientExe, ec)) {
        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(sei);
        sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
        sei.lpFile = clientExe.c_str();
        sei.lpParameters = L"/shutdown";
        sei.nShow = SW_HIDE;
        if (ShellExecuteExW(&sei) && sei.hProcess) {
            WaitForSingleObject(sei.hProcess, 5000);
            CloseHandle(sei.hProcess);
        }
    }

    const uint64_t deadline = GetTickCount64() + static_cast<uint64_t>(maxWaitMs);
    while (GetTickCount64() < deadline) {
        if (!IsProcessRunningByName(L"vmmemWSA") && !IsProcessRunningByName(L"OpenWsaDeviceHost.exe")) {
            Sleep(400); // Extra settle time for Hyper-V VHDX handle release
            return true;
        }
        Sleep(250);
    }
    return !IsProcessRunningByName(L"vmmemWSA");
}

void LaunchWsaNormalBoot() {
    std::filesystem::path alias;
    wchar_t localAppData[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH) > 0) {
        const auto cand = std::filesystem::path(localAppData) / L"Microsoft" / L"WindowsApps" / L"WsaClient.exe";
        // Note: WindowsApps\WsaClient.exe is an MSIX App Execution Alias reparse point;
        // std::filesystem::exists() throws ERROR_CANT_ACCESS_FILE on it! Use GetFileAttributesW.
        if (GetFileAttributesW(cand.c_str()) != INVALID_FILE_ATTRIBUTES) {
            alias = cand;
        }
    }
    if (alias.empty()) {
        alias = std::filesystem::path(g_app.wsaDir) / L"WsaClient" / L"WsaClient.exe";
    }
    AllowSetForegroundWindow(ASFW_ANY);
    ShellExecuteW(nullptr, L"open", alias.c_str(), L"/launch wsa://com.android.settings", nullptr, SW_SHOWNORMAL);
}

void RefreshBootState() {
    if (!LoadBootloaderState(g_app.blState)) {
        g_app.blState.locked = true;
        g_app.blState.oemUnlockAllowed = true;
    }
    const std::wstring bootVhdx = (std::filesystem::path(g_app.wsaDir) / L"boot.vhdx").wstring();
    g_app.bootInfoValid = InspectBootVhdx(bootVhdx, g_app.bootInfo, nullptr);
}

void LoadRealLogsForViewer() {
    g_app.viewerLines.clear();
    g_app.viewerScroll = 0;

    auto readTail = [&](const std::wstring& title, const std::wstring& path, size_t maxLines) {
        g_app.viewerLines.push_back(L"=== " + title + L" ===");
        std::ifstream f(path, std::ios::binary);
        if (!f.is_open()) {
            g_app.viewerLines.push_back(L"  (not found: " + path + L")");
            return;
        }
        std::vector<std::wstring> tmp;
        std::string line;
        while (std::getline(f, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const int n = MultiByteToWideChar(CP_UTF8, 0, line.c_str(), static_cast<int>(line.size()), nullptr, 0);
            std::wstring wl(n > 0 ? static_cast<size_t>(n) : 0, L'\0');
            if (n > 0) MultiByteToWideChar(CP_UTF8, 0, line.c_str(), static_cast<int>(line.size()), wl.data(), n);
            tmp.push_back(std::move(wl));
        }
        const size_t start = tmp.size() > maxLines ? (tmp.size() - maxLines) : 0;
        for (size_t i = start; i < tmp.size(); ++i) {
            g_app.viewerLines.push_back(tmp[i]);
        }
        g_app.viewerLines.push_back(L"");
    };

    g_app.viewerLines.push_back(L"=== Recovery Session Log ===");
    {
        std::lock_guard<std::mutex> lock(g_app.logMutex);
        for (const auto& l : g_app.logs) {
            g_app.viewerLines.push_back(l);
        }
    }
    g_app.viewerLines.push_back(L"");
    readTail(L"OpenWsaService.log", L"C:\\ProgramData\\OpenWsaService\\OpenWsaService.log", 80);
    wchar_t localApp[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", localApp, MAX_PATH) > 0) {
        readTail(L"OpenWsaClient.log", std::wstring(localApp) + L"\\Temp\\OpenWsaClient.log", 60);
    }
}

void RebuildMenuForMode(ScreenMode mode) {
    g_app.mode = mode;
    g_app.items.clear();
    g_app.selected = 0;
    g_app.hovered = -1;

    switch (mode) {
    case ScreenMode::Bootloader:
        // Exact Pixel 6-10 Tensor Fastboot Mode action cycle
        g_app.items.push_back({L"Start",              ActionId::RebootSystem,      kColPixelGreen});
        g_app.items.push_back({L"Restart bootloader", ActionId::RestartBootloader, kColPixelOrange});
        g_app.items.push_back({L"Recovery mode",      ActionId::EnterRecovery,     kColPixelRed});
        g_app.items.push_back({L"Enter fastbootd",    ActionId::EnterFastbootd,    kColPixelBlue});
        g_app.items.push_back({L"Power off",          ActionId::PowerOff,          kColPixelRed});
        break;

    case ScreenMode::Recovery: {
        // Exact AOSP Android 14/15 Recovery menu sequence + Rollback safety net
        g_app.items.push_back({L"Reboot system now",                             ActionId::RebootSystem,       kColAospMenu});
        g_app.items.push_back({L"Reboot to bootloader",                          ActionId::RestartBootloader,  kColAospMenu});
        g_app.items.push_back({L"Enter fastboot",                                ActionId::EnterFastbootd,     kColAospMenu});
        g_app.items.push_back({L"Apply update from local file (.zip/.vhdx/.img)",ActionId::ApplyUpdateLocal,   kColAospMenu});
        std::wstring rbSummary;
        if (HasAvailableRollback(&rbSummary)) {
            g_app.items.push_back({L"Rollback last update (" + rbSummary + L")", ActionId::RollbackLastUpdate, kColAospInfo});
        }
        g_app.items.push_back({L"Wipe data/factory reset",                       ActionId::WipeDataPrompt,     kColAospMenu});
        g_app.items.push_back({L"View recovery logs",                            ActionId::ViewLogs,           kColAospMenu});
        g_app.items.push_back({L"Power off",                                     ActionId::PowerOff,           kColAospMenu});
        break;
    }

    case ScreenMode::Fastbootd: {
        // Android 14/15 Userspace fastbootd (multi-partition flashing, ROM zip, rollback & unlock/lock!)
        g_app.items.push_back({L"Reboot system now",                             ActionId::RebootSystem,       kColPixelBlue});
        g_app.items.push_back({L"Enter recovery",                                ActionId::EnterRecovery,      kColPixelBlue});
        g_app.items.push_back({L"Reboot to bootloader",                          ActionId::RestartBootloader,  kColPixelBlue});
        g_app.items.push_back({L"Flash ROM package (.zip)",                      ActionId::FlashRomZip,        kColPixelBlue});
        g_app.items.push_back({L"Flash boot (.img / .vhdx)",                     ActionId::FlashBootImg,       kColPixelBlue});
        g_app.items.push_back({L"Flash system (.vhdx / .img)",                   ActionId::FlashSystemImg,     kColPixelBlue});
        g_app.items.push_back({L"Flash vendor (.vhdx / .img)",                   ActionId::FlashVendorImg,     kColPixelBlue});
        g_app.items.push_back({L"Flash product (.vhdx / .img)",                  ActionId::FlashProductImg,    kColPixelBlue});
        g_app.items.push_back({L"Flash system_ext (.vhdx / .img)",               ActionId::FlashSystemExtImg,  kColPixelBlue});
        if (HasAvailableRollback()) {
            g_app.items.push_back({L"Rollback last update",                      ActionId::RollbackLastUpdate, kColPixelOrange});
        }
        g_app.items.push_back({L"Restore stock boot.vhdx",                       ActionId::RestoreStockBoot,   kColPixelBlue});
        g_app.items.push_back({g_app.blState.locked ? L"Unlock bootloader" : L"Lock bootloader",
                                                                                 ActionId::ToggleLockPrompt,   kColPixelOrange});
        g_app.items.push_back({L"Power off",                                     ActionId::PowerOff,           kColPixelBlue});
        break;
    }

    case ScreenMode::ConfirmWipe:
        // Exact AOSP Recovery secondary wipe confirmation (Cancel default!)
        g_app.items.push_back({L"Cancel",             ActionId::WipeDataCancel,  kColAospMenu});
        g_app.items.push_back({L"Factory data reset", ActionId::WipeDataExecute, kColPixelRed});
        break;

    case ScreenMode::ConfirmUnlock:
        // Official AOSP / Pixel CDD Unlock/Lock confirmation screen
        if (g_app.blState.locked) {
            g_app.items.push_back({L"Do not unlock the bootloader", ActionId::ToggleLockCancel,  kColPixelGreen});
            g_app.items.push_back({L"Unlock the bootloader",        ActionId::ToggleLockExecute, kColPixelRed});
        } else {
            g_app.items.push_back({L"Do not lock the bootloader",   ActionId::ToggleLockCancel,  kColPixelGreen});
            g_app.items.push_back({L"Lock the bootloader",          ActionId::ToggleLockExecute, kColPixelOrange});
        }
        break;

    case ScreenMode::AvbRed:
        // Official Google AVB 2.0 Red State (corrupt / locked modification)
        if (HasAvailableRollback()) {
            g_app.items.push_back({L"Rollback last update",    ActionId::RollbackLastUpdate, kColPixelGreen});
        }
        g_app.items.push_back({L"Restore stock boot.vhdx", ActionId::RestoreStockBoot, kColPixelGreen});
        g_app.items.push_back({L"Enter Recovery",          ActionId::EnterRecovery,    kColPixelBlue});
        g_app.items.push_back({L"Enter fastbootd",         ActionId::EnterFastbootd,   kColPixelOrange});
        g_app.items.push_back({L"Power off",               ActionId::PowerOff,         kColPixelRed});
        break;

    case ScreenMode::AutoWipe:
    case ScreenMode::ViewLogs:
        break;
    }

    if (g_app.hwnd) {
        InvalidateRect(g_app.hwnd, nullptr, FALSE);
    }
}

void RunWipeWorker(bool autoRebootAfter) {
    if (g_app.busy.exchange(true)) return;
    g_app.progress.store(0.05f);
    g_app.busyHeadline = L"Wiping data...";
    if (g_app.hwnd) InvalidateRect(g_app.hwnd, nullptr, FALSE);

    std::thread([autoRebootAfter]() {
        bool ok = false;
        try {
            AppendLog(L"");
            AppendLog(L"-- Wiping data...");
            g_app.progress.store(0.15f);

            if (!ShutdownWsaAndWaitVmExit(15000)) {
                AppendLog(L"E: Timed out waiting for vmmemWSA to release VHDX.");
                g_app.busy.store(false);
                if (g_app.hwnd) PostMessageW(g_app.hwnd, kMsgWorkerDone, 0, 0);
                return;
            }

            g_app.progress.store(0.35f);
            const std::wstring lc = ResolveLocalCacheDir();
            if (lc.empty()) {
                AppendLog(L"E: OpenWSA LocalCache directory not found.");
                g_app.busy.store(false);
                if (g_app.hwnd) PostMessageW(g_app.hwnd, kMsgWorkerDone, 0, 0);
                return;
            }

            const std::wstring uPath = (std::filesystem::path(lc) / L"userdata.vhdx").wstring();
            const std::wstring mPath = (std::filesystem::path(lc) / L"metadata.vhdx").wstring();
            const std::wstring miscPath = (std::filesystem::path(g_app.wsaDir) / L"misc.vhdx").wstring();

            AppendLog(L"Formatting /data...");
            g_app.progress.store(0.55f);
            Sleep(180);
            AppendLog(L"Formatting /metadata...");
            g_app.progress.store(0.75f);

            std::wstring err;
            ok = PerformFactoryReset(uPath, mPath, &err);
            std::error_code ec;
            if (std::filesystem::exists(miscPath, ec)) {
                ClearMiscBcbInVhdx(miscPath);
            }

            if (ok) {
                g_app.progress.store(1.0f);
                AppendLog(L"Data wipe complete.");
                if (autoRebootAfter) {
                    AppendLog(L"Rebooting into fresh Android system...");
                    Sleep(900);
                    LaunchWsaNormalBoot();
                    if (g_app.hwnd) PostMessageW(g_app.hwnd, kMsgAutoClose, 0, 0);
                }
            } else {
                AppendLog(L"E: Data wipe failed: " + err);
            }
        } catch (const std::exception& e) {
            std::string what = e.what();
            std::wstring wWhat(what.begin(), what.end());
            AppendLog(L"E: Unexpected wipe exception: " + wWhat);
        } catch (...) {
            AppendLog(L"E: Unexpected unknown exception during wipe.");
        }
        g_app.busy.store(false);
        if (g_app.hwnd) PostMessageW(g_app.hwnd, kMsgWorkerDone, ok ? 1 : 0, autoRebootAfter ? 1 : 0);
    }).detach();
}

void RunToggleLockWorker(bool targetLocked) {
    if (g_app.busy.exchange(true)) return;
    g_app.progress.store(0.10f);
    g_app.busyHeadline = targetLocked ? L"Locking bootloader..." : L"Unlocking bootloader...";
    if (g_app.hwnd) InvalidateRect(g_app.hwnd, nullptr, FALSE);

    std::thread([targetLocked]() {
        AppendLog(L"");
        AppendLog(targetLocked ? L"-- Locking bootloader (CDD wipe)..." : L"-- Unlocking bootloader (CDD wipe)...");
        if (!ShutdownWsaAndWaitVmExit(15000)) {
            AppendLog(L"E: VM still active; cannot modify bootloader state.");
            g_app.busy.store(false);
            if (g_app.hwnd) PostMessageW(g_app.hwnd, kMsgWorkerDone, 0, 0);
            return;
        }

        // Android CDD mandate: wipe userdata before committing lock-state transition!
        g_app.progress.store(0.45f);
        const std::wstring lc = ResolveLocalCacheDir();
        if (!lc.empty()) {
            AppendLog(L"Formatting /data (CDD security wipe)...");
            const std::wstring uPath = (std::filesystem::path(lc) / L"userdata.vhdx").wstring();
            const std::wstring mPath = (std::filesystem::path(lc) / L"metadata.vhdx").wstring();
            std::wstring wipeErr;
            if (!PerformFactoryReset(uPath, mPath, &wipeErr)) {
                AppendLog(L"W: Userdata wipe warning: " + wipeErr);
            }
        }

        g_app.progress.store(0.85f);
        g_app.blState.locked = targetLocked;
        g_app.blState.lastBootError.clear();
        if (SaveBootloaderState(g_app.blState)) {
            g_app.progress.store(1.0f);
            AppendLog(targetLocked ? L"Device state is now: locked." : L"Device state is now: unlocked.");
        } else {
            AppendLog(L"E: Failed saving bootloader_state.json.");
        }
        RefreshBootState();
        g_app.busy.store(false);
        if (g_app.hwnd) PostMessageW(g_app.hwnd, kMsgWorkerDone, 1, 2);
    }).detach();
}

void RunRestoreStockBoot() {
    if (g_app.busy.exchange(true)) return;
    g_app.progress.store(0.15f);
    g_app.busyHeadline = L"Restoring stock boot...";
    if (g_app.hwnd) InvalidateRect(g_app.hwnd, nullptr, FALSE);

    std::thread([]() {
        AppendLog(L"");
        AppendLog(L"-- Restoring stock boot.vhdx...");
        if (!ShutdownWsaAndWaitVmExit(15000)) {
            AppendLog(L"E: VM still active; cannot restore boot.vhdx.");
            g_app.busy.store(false);
            if (g_app.hwnd) PostMessageW(g_app.hwnd, kMsgWorkerDone, 0, 0);
            return;
        }

        const std::wstring stock = g_app.blState.stockBootBackupPath.empty()
            ? (std::filesystem::path(kBootCacheDir) / L"boot.stock.vhdx").wstring()
            : g_app.blState.stockBootBackupPath;
        const std::wstring bootVhdx = (std::filesystem::path(g_app.wsaDir) / L"boot.vhdx").wstring();
        g_app.progress.store(0.55f);

        std::error_code ec;
        if (!std::filesystem::exists(stock, ec)) {
            AppendLog(L"E: Stock backup not found: " + stock);
        } else if (CopyFileW(stock.c_str(), bootVhdx.c_str(), FALSE)) {
            g_app.blState.activeBootSha256 = g_app.blState.stockBootSha256;
            g_app.blState.hasMagiskRamdisk = false;
            g_app.blState.lastBootError.clear();
            SaveBootloaderState(g_app.blState);
            RefreshBootState();
            g_app.progress.store(1.0f);
            AppendLog(L"Stock boot.vhdx restored successfully.");
        } else {
            AppendLog(L"E: CopyFileW failed err=" + std::to_wstring(GetLastError()));
        }
        g_app.busy.store(false);
        if (g_app.hwnd) PostMessageW(g_app.hwnd, kMsgWorkerDone, 1, 3);
    }).detach();
}

std::wstring InferPartitionFromPath(const std::wstring& path) {
    std::wstring stem = std::filesystem::path(path).stem().wstring();
    for (auto& c : stem) c = static_cast<wchar_t>(std::towlower(c));
    if (stem.find(L"system_ext") != std::wstring::npos) return L"system_ext";
    if (stem.find(L"system") != std::wstring::npos) return L"system";
    if (stem.find(L"product") != std::wstring::npos) return L"product";
    if (stem.find(L"vendor") != std::wstring::npos) return L"vendor";
    if (stem.find(L"boot") != std::wstring::npos) return L"boot";
    // Fallback: inspect ANDROID! boot magic
    BootImageInfo bi{};
    if (InspectBootImageFile(path, bi, nullptr) && bi.valid) return L"boot";
    return {};
}

bool HasZipExtension(const std::wstring& path) {
    std::wstring ext = std::filesystem::path(path).extension().wstring();
    for (auto& c : ext) c = static_cast<wchar_t>(std::towlower(c));
    return ext == L".zip";
}

void RunFlashSinglePartitionWorker(const std::wstring& partName, const std::wstring& srcPath) {
    if (g_app.busy.exchange(true)) return;
    g_app.progress.store(0.05f);
    g_app.busyHeadline = L"Flashing " + partName + L"...";
    if (g_app.hwnd) InvalidateRect(g_app.hwnd, nullptr, FALSE);

    std::thread([partName, srcPath]() {
        AppendLog(L"");
        AppendLog(L"-- Flashing " + partName + L": " + std::filesystem::path(srcPath).filename().wstring());
        if (!ShutdownWsaAndWaitVmExit(15000)) {
            AppendLog(L"E: VM still active; cannot flash " + partName + L".");
            g_app.busy.store(false);
            if (g_app.hwnd) PostMessageW(g_app.hwnd, kMsgWorkerDone, 0, 0);
            return;
        }
        std::wstring err;
        const bool ok = FlashSinglePartition(
            g_app.wsaDir,
            partName,
            srcPath,
            g_app.blState,
            true,
            [](const std::wstring& s) { AppendLog(s); },
            [](float p) {
                g_app.progress.store(std::clamp(p, 0.0f, 1.0f));
                if (g_app.hwnd) PostMessageW(g_app.hwnd, kMsgWorkerUpdate, 0, 0);
            },
            &err);
        if (ok) {
            RefreshBootState();
            AppendLog(L"Finished flashing " + partName + L" successfully.");
        } else {
            AppendLog(L"E: Flash " + partName + L" failed: " + err);
        }
        g_app.busy.store(false);
        if (g_app.hwnd) PostMessageW(g_app.hwnd, kMsgWorkerDone, ok ? 1 : 0, 4);
    }).detach();
}

void RunFlashRomZipWorker(const std::wstring& zipPath) {
    if (g_app.busy.exchange(true)) return;
    g_app.progress.store(0.05f);
    g_app.busyHeadline = L"Installing ROM package...";
    if (g_app.hwnd) InvalidateRect(g_app.hwnd, nullptr, FALSE);

    std::thread([zipPath]() {
        AppendLog(L"");
        AppendLog(L"-- Installing ROM package: " + std::filesystem::path(zipPath).filename().wstring());
        if (!ShutdownWsaAndWaitVmExit(15000)) {
            AppendLog(L"E: VM still active; cannot install ROM package.");
            g_app.busy.store(false);
            if (g_app.hwnd) PostMessageW(g_app.hwnd, kMsgWorkerDone, 0, 0);
            return;
        }
        std::wstring err;
        const auto res = FlashRomZipPackage(
            g_app.wsaDir,
            zipPath,
            g_app.blState,
            [](const std::wstring& s) { AppendLog(s); },
            [](float p) {
                g_app.progress.store(std::clamp(p, 0.0f, 1.0f));
                if (g_app.hwnd) PostMessageW(g_app.hwnd, kMsgWorkerUpdate, 0, 0);
            },
            &err);
        if (res.ok) {
            if (res.requestedWipeData) {
                AppendLog(L"Package manifest requested data wipe -> formatting /data...");
                const std::wstring lc = ResolveLocalCacheDir();
                if (!lc.empty()) {
                    std::wstring wipeErr;
                    PerformFactoryReset(
                        (std::filesystem::path(lc) / L"userdata.vhdx").wstring(),
                        (std::filesystem::path(lc) / L"metadata.vhdx").wstring(),
                        &wipeErr);
                }
            }
            RefreshBootState();
        } else {
            AppendLog(L"E: ROM install failed: " + err);
        }
        g_app.busy.store(false);
        if (g_app.hwnd) PostMessageW(g_app.hwnd, kMsgWorkerDone, res.ok ? 1 : 0, 4);
    }).detach();
}

void RunRollbackWorker() {
    if (g_app.busy.exchange(true)) return;
    g_app.progress.store(0.10f);
    g_app.busyHeadline = L"Rolling back last update...";
    if (g_app.hwnd) InvalidateRect(g_app.hwnd, nullptr, FALSE);

    std::thread([]() {
        AppendLog(L"");
        AppendLog(L"-- Rolling back last update...");
        if (!ShutdownWsaAndWaitVmExit(15000)) {
            AppendLog(L"E: VM still active; cannot rollback partitions.");
            g_app.busy.store(false);
            if (g_app.hwnd) PostMessageW(g_app.hwnd, kMsgWorkerDone, 0, 0);
            return;
        }
        std::wstring err;
        const bool ok = RestoreLastRollback(
            g_app.wsaDir,
            g_app.blState,
            [](const std::wstring& s) { AppendLog(s); },
            [](float p) {
                g_app.progress.store(std::clamp(p, 0.0f, 1.0f));
                if (g_app.hwnd) PostMessageW(g_app.hwnd, kMsgWorkerUpdate, 0, 0);
            },
            &err);
        if (ok) {
            RefreshBootState();
        } else {
            AppendLog(L"E: Rollback failed: " + err);
        }
        g_app.busy.store(false);
        if (g_app.hwnd) PostMessageW(g_app.hwnd, kMsgWorkerDone, ok ? 1 : 0, 3);
    }).detach();
}

void PickAndApplyLocalUpdate() {
    if (g_app.blState.locked) {
        AppendLog(L"E: Flashing is not allowed in LOCKED state. Unlock bootloader in fastbootd first.");
        return;
    }
    wchar_t fileBuf[MAX_PATH]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_app.hwnd;
    ofn.lpstrFilter = L"OpenWSA ROM / Image (*.zip;*.vhdx;*.img)\0*.zip;*.vhdx;*.img\0ROM Package (*.zip)\0*.zip\0Partition VHDX (*.vhdx)\0*.vhdx\0Raw/Sparse Image (*.img)\0*.img\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = L"Select OpenWSA ROM (.zip) or Partition Image (.vhdx / .img)";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return;

    const std::wstring chosen(fileBuf);
    if (HasZipExtension(chosen)) {
        RunFlashRomZipWorker(chosen);
    } else {
        const std::wstring part = InferPartitionFromPath(chosen);
        if (part.empty()) {
            AppendLog(L"E: Cannot infer partition name from filename '" + std::filesystem::path(chosen).filename().wstring() +
                      L"'. Name it boot/system/vendor/product/system_ext.* or flash from fastbootd.");
            return;
        }
        RunFlashSinglePartitionWorker(part, chosen);
    }
}

void PickAndFlashSpecificPartition(const std::wstring& partName, bool zipOnly = false) {
    if (g_app.blState.locked) {
        AppendLog(L"E: Flashing is not allowed in LOCKED state. Unlock bootloader first.");
        return;
    }
    wchar_t fileBuf[MAX_PATH]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_app.hwnd;
    ofn.lpstrFilter = zipOnly
        ? L"OpenWSA ROM Package (*.zip)\0*.zip\0All Files (*.*)\0*.*\0"
        : L"Partition Image (*.vhdx;*.img)\0*.vhdx;*.img\0VHDX (*.vhdx)\0*.vhdx\0Raw/Sparse/Boot Image (*.img)\0*.img\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = MAX_PATH;
    const std::wstring title = zipOnly ? L"Select OpenWSA ROM Package (.zip)" : (L"Select image for " + partName + L" partition");
    ofn.lpstrTitle = title.c_str();
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn)) {
        if (zipOnly) RunFlashRomZipWorker(fileBuf);
        else RunFlashSinglePartitionWorker(partName, fileBuf);
    }
}

void ExecuteAction(ActionId act) {
    if (g_app.busy.load()) return;

    switch (act) {
    case ActionId::RebootSystem: {
        g_app.blState.nextBootMode.clear();
        SaveBootloaderState(g_app.blState);
        const std::wstring miscPath = (std::filesystem::path(g_app.wsaDir) / L"misc.vhdx").wstring();
        std::error_code ec;
        if (std::filesystem::exists(miscPath, ec)) ClearMiscBcbInVhdx(miscPath);
        LaunchWsaNormalBoot();
        PostQuitMessage(0);
        break;
    }
    case ActionId::RestartBootloader:
        RefreshBootState();
        g_app.enterReason = L"reboot bootloader";
        AppendLog(L"Restarting bootloader...");
        RebuildMenuForMode(ScreenMode::Bootloader);
        break;

    case ActionId::EnterRecovery:
        RefreshBootState();
        RebuildMenuForMode(ScreenMode::Recovery);
        break;

    case ActionId::EnterFastbootd:
        RefreshBootState();
        RebuildMenuForMode(ScreenMode::Fastbootd);
        break;

    case ActionId::PowerOff:
        ShutdownWsaAndWaitVmExit(8000);
        PostQuitMessage(0);
        break;

    case ActionId::ApplyUpdateLocal:
        PickAndApplyLocalUpdate();
        break;

    case ActionId::FlashRomZip:
        PickAndFlashSpecificPartition(L"rom", true);
        break;

    case ActionId::FlashBootImg:
        PickAndFlashSpecificPartition(L"boot", false);
        break;

    case ActionId::FlashSystemImg:
        PickAndFlashSpecificPartition(L"system", false);
        break;

    case ActionId::FlashVendorImg:
        PickAndFlashSpecificPartition(L"vendor", false);
        break;

    case ActionId::FlashProductImg:
        PickAndFlashSpecificPartition(L"product", false);
        break;

    case ActionId::FlashSystemExtImg:
        PickAndFlashSpecificPartition(L"system_ext", false);
        break;

    case ActionId::RollbackLastUpdate:
        RunRollbackWorker();
        break;

    case ActionId::RestoreStockBoot:
        RunRestoreStockBoot();
        break;

    case ActionId::WipeDataPrompt:
        g_app.returnMode = g_app.mode;
        RebuildMenuForMode(ScreenMode::ConfirmWipe);
        break;

    case ActionId::WipeDataCancel:
        RebuildMenuForMode(g_app.returnMode);
        break;

    case ActionId::WipeDataExecute:
        RebuildMenuForMode(ScreenMode::Recovery);
        RunWipeWorker(false);
        break;

    case ActionId::ToggleLockPrompt:
        if (g_app.blState.locked && !g_app.blState.oemUnlockAllowed) {
            AppendLog(L"E: OEM unlocking is disabled (get_unlock_ability = 0).");
            return;
        }
        g_app.returnMode = g_app.mode;
        RebuildMenuForMode(ScreenMode::ConfirmUnlock);
        break;

    case ActionId::ToggleLockCancel:
        RebuildMenuForMode(g_app.returnMode);
        break;

    case ActionId::ToggleLockExecute: {
        const bool targetLocked = !g_app.blState.locked;
        RebuildMenuForMode(ScreenMode::Fastbootd);
        RunToggleLockWorker(targetLocked);
        break;
    }

    case ActionId::ViewLogs:
        g_app.returnMode = g_app.mode;
        LoadRealLogsForViewer();
        RebuildMenuForMode(ScreenMode::ViewLogs);
        break;

    case ActionId::ReturnFromLogs:
        RebuildMenuForMode(g_app.returnMode);
        break;

    case ActionId::None:
        break;
    }
}

// =========================================================================
// Direct2D + DirectWrite Renderer (HiDPI sharp vector, zero GDI!)
// =========================================================================
bool InitD2DResources() {
    if (!g_app.d2dFactory) {
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, g_app.d2dFactory.GetAddressOf()))) {
            return false;
        }
    }
    if (!g_app.dwriteFactory) {
        if (FAILED(DWriteCreateFactory(
                DWRITE_FACTORY_TYPE_SHARED,
                __uuidof(IDWriteFactory),
                reinterpret_cast<IUnknown**>(g_app.dwriteFactory.GetAddressOf())))) {
            return false;
        }
    }
    auto makeFmt = [](ComPtr<IDWriteTextFormat>& out, const wchar_t* family, float sz,
                      DWRITE_FONT_WEIGHT w = DWRITE_FONT_WEIGHT_NORMAL,
                      DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING) {
        if (out) return;
        g_app.dwriteFactory->CreateTextFormat(
            family, nullptr, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            sz, L"en-us", out.GetAddressOf());
        if (out) {
            out->SetTextAlignment(align);
            out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    };
    makeFmt(g_app.fmtHeader,      L"Consolas", 16.0f, DWRITE_FONT_WEIGHT_BOLD);
    makeFmt(g_app.fmtMenu,        L"Consolas", 15.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    makeFmt(g_app.fmtMono,        L"Consolas", 13.5f, DWRITE_FONT_WEIGHT_NORMAL);
    makeFmt(g_app.fmtMonoSmall,   L"Consolas", 12.0f, DWRITE_FONT_WEIGHT_NORMAL);
    makeFmt(g_app.fmtFastbootBox, L"Segoe UI", 21.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
    makeFmt(g_app.fmtTitleBig,    L"Segoe UI", 24.0f, DWRITE_FONT_WEIGHT_BOLD);
    makeFmt(g_app.fmtBody,        L"Segoe UI", 14.5f, DWRITE_FONT_WEIGHT_NORMAL);
    if (g_app.fmtBody) {
        g_app.fmtBody->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        g_app.fmtBody->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    }

    if (!g_app.hwnd) {
        return g_app.d2dFactory != nullptr && g_app.dwriteFactory != nullptr;
    }
    if (!g_app.rt && g_app.hwnd) {
        RECT rc{};
        GetClientRect(g_app.hwnd, &rc);
        const UINT w = static_cast<UINT>((std::max)(1L, rc.right - rc.left));
        const UINT h = static_cast<UINT>((std::max)(1L, rc.bottom - rc.top));
        D2D1_RENDER_TARGET_PROPERTIES rtProps = D2D1::RenderTargetProperties();
        const UINT dpi = GetDpiForWindow(g_app.hwnd);
        const float fDpi = dpi > 0 ? static_cast<float>(dpi) : 96.0f;
        rtProps.dpiX = fDpi;
        rtProps.dpiY = fDpi;
        if (FAILED(g_app.d2dFactory->CreateHwndRenderTarget(
                rtProps,
                D2D1::HwndRenderTargetProperties(g_app.hwnd, D2D1::SizeU(w, h), D2D1_PRESENT_OPTIONS_NONE),
                g_app.rt.GetAddressOf()))) {
            return false;
        }
        g_app.rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        g_app.rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        g_app.rt->CreateSolidColorBrush(kColWhite, g_app.brush.GetAddressOf());
    }
    return g_app.rt != nullptr;
}

void DrawTextBox(const std::wstring& s, const ComPtr<IDWriteTextFormat>& fmt, const D2D1_RECT_F& rc, const D2D1_COLOR_F& col) {
    if (!g_app.rt || !fmt || !g_app.brush) return;
    g_app.brush->SetColor(col);
    g_app.rt->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), fmt.Get(), rc, g_app.brush.Get());
}

void DrawWarningTriangle(float cx, float cy, float radius, const D2D1_COLOR_F& col) {
    ComPtr<ID2D1PathGeometry> geo;
    if (FAILED(g_app.d2dFactory->CreatePathGeometry(geo.GetAddressOf()))) return;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geo->Open(sink.GetAddressOf()))) return;
    const float h = radius * 1.72f;
    sink->BeginFigure(D2D1::Point2F(cx, cy - h * 0.58f), D2D1_FIGURE_BEGIN_HOLLOW);
    sink->AddLine(D2D1::Point2F(cx + radius, cy + h * 0.42f));
    sink->AddLine(D2D1::Point2F(cx - radius, cy + h * 0.42f));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    sink->Close();
    g_app.brush->SetColor(col);
    g_app.rt->DrawGeometry(geo.Get(), g_app.brush.Get(), 3.2f);
    // Crisp exclamation mark
    g_app.rt->DrawLine(D2D1::Point2F(cx, cy - h * 0.18f), D2D1::Point2F(cx, cy + h * 0.14f), g_app.brush.Get(), 3.4f);
    g_app.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy + h * 0.28f), 2.3f, 2.3f), g_app.brush.Get());
}

void DrawConsoleTail(float x0, float y0, float w, float h, bool showApiHeader) {
    float y = y0;
    if (showApiHeader) {
        DrawTextBox(L"Supported API: 3", g_app.fmtMono, D2D1::RectF(x0, y, x0 + w, y + 20.0f), kColAospInfo);
        y += 22.0f;
    }

    if (g_app.busy.load()) {
        const float p = std::clamp(g_app.progress.load(), 0.0f, 1.0f);
        const D2D1_RECT_F track = D2D1::RectF(x0, y + 4.0f, x0 + w, y + 10.0f);
        g_app.brush->SetColor(RgbF(38, 42, 50));
        g_app.rt->FillRoundedRectangle(D2D1::RoundedRect(track, 3.0f, 3.0f), g_app.brush.Get());
        const D2D1_RECT_F fill = D2D1::RectF(x0, y + 4.0f, x0 + w * p, y + 10.0f);
        g_app.brush->SetColor(kColAospMenu);
        g_app.rt->FillRoundedRectangle(D2D1::RoundedRect(fill, 3.0f, 3.0f), g_app.brush.Get());
        y += 18.0f;
    }

    std::vector<std::wstring> snap;
    {
        std::lock_guard<std::mutex> lock(g_app.logMutex);
        snap = g_app.logs;
    }
    const float lineH = 18.0f;
    const int maxRows = (std::max)(1, static_cast<int>((y0 + h - y) / lineH));
    const size_t start = snap.size() > static_cast<size_t>(maxRows) ? (snap.size() - static_cast<size_t>(maxRows)) : 0;
    for (size_t i = start; i < snap.size(); ++i) {
        D2D1_COLOR_F col = kColAospLog;
        if (snap[i].rfind(L"E:", 0) == 0) col = kColPixelRed;
        else if (snap[i].rfind(L"W:", 0) == 0) col = kColAospInfo;
        DrawTextBox(snap[i], g_app.fmtMonoSmall, D2D1::RectF(x0, y, x0 + w, y + lineH), col);
        y += lineH;
    }
}

void RenderBootloaderScreen(float W, float H) {
    // Authentic modern Google Pixel 6-10 Tensor Fastboot Mode (NO cartoon robot!)
    if (g_app.items.empty()) return;
    const int idx = std::clamp(g_app.selected, 0, static_cast<int>(g_app.items.size()) - 1);
    const auto& cur = g_app.items[static_cast<size_t>(idx)];

    // Top-right framed action box + right-pointing Power arrow (Pixel signature!)
    const float boxW = 316.0f;
    const float boxH = 56.0f;
    const float boxR = W - 44.0f;
    const float boxL = boxR - boxW;
    const float boxT = 44.0f;
    const float boxB = boxT + boxH;

    // Horizontal top & bottom colored rules + subtle dark fill (clean Pixel Tensor style)
    g_app.brush->SetColor(RgbF(16, 18, 22));
    g_app.rt->FillRectangle(D2D1::RectF(boxL, boxT, boxR, boxB), g_app.brush.Get());
    g_app.brush->SetColor(cur.accent);
    g_app.rt->DrawLine(D2D1::Point2F(boxL, boxT), D2D1::Point2F(boxR, boxT), g_app.brush.Get(), 2.8f);
    g_app.rt->DrawLine(D2D1::Point2F(boxL, boxB), D2D1::Point2F(boxR, boxB), g_app.brush.Get(), 2.8f);
    g_app.rt->DrawLine(D2D1::Point2F(boxL, boxT), D2D1::Point2F(boxL, boxB), g_app.brush.Get(), 2.0f);

    // Right-pointing arrow head toward power edge
    ComPtr<ID2D1PathGeometry> arrow;
    if (SUCCEEDED(g_app.d2dFactory->CreatePathGeometry(arrow.GetAddressOf()))) {
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(arrow->Open(sink.GetAddressOf()))) {
            sink->BeginFigure(D2D1::Point2F(boxR, boxT), D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine(D2D1::Point2F(boxR + 22.0f, (boxT + boxB) * 0.5f));
            sink->AddLine(D2D1::Point2F(boxR, boxB));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
            g_app.brush->SetColor(cur.accent);
            g_app.rt->FillGeometry(arrow.Get(), g_app.brush.Get());
        }
    }

    DrawTextBox(cur.label, g_app.fmtFastbootBox, D2D1::RectF(boxL + 36.0f, boxT, boxR - 36.0f, boxB), cur.accent);

    // Subtle < / > mouse cycle hit targets inside left/right ends of box
    const D2D1_RECT_F prevRc = D2D1::RectF(boxL, boxT, boxL + 36.0f, boxB);
    const D2D1_RECT_F nextRc = D2D1::RectF(boxR - 36.0f, boxT, boxR, boxB);
    const D2D1_RECT_F okRc   = D2D1::RectF(boxL + 36.0f, boxT, boxR - 36.0f, boxB);
    DrawTextBox(L"‹", g_app.fmtFastbootBox, prevRc, kColMuted);
    DrawTextBox(L"›", g_app.fmtFastbootBox, nextRc, kColMuted);
    g_app.hitZones.push_back({prevRc, -1, 1});
    g_app.hitZones.push_back({nextRc, -1, 2});
    g_app.hitZones.push_back({okRc, idx, 3});

    // Subtle selector index dots directly under the box
    const float dotsY = boxB + 14.0f;
    const float dotsW = static_cast<float>(g_app.items.size()) * 14.0f;
    const float dotsX0 = (boxL + boxR) * 0.5f - dotsW * 0.5f + 7.0f;
    for (size_t i = 0; i < g_app.items.size(); ++i) {
        g_app.brush->SetColor(static_cast<int>(i) == idx ? cur.accent : RgbF(60, 64, 72));
        g_app.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dotsX0 + static_cast<float>(i) * 14.0f, dotsY),
                                            static_cast<int>(i) == idx ? 3.5f : 2.3f,
                                            static_cast<int>(i) == idx ? 3.5f : 2.3f),
                              g_app.brush.Get());
    }

    // Minimalist modern Tensor warning triangle icon (top-left, crisp geometric vector — NO robot!)
    DrawWarningTriangle(68.0f, 76.0f, 24.0f, kColPixelRed);

    // Bold Red "Fastboot Mode" header + clean Pixel Tensor device telemetry
    const float x0 = 44.0f;
    float y = 178.0f;
    DrawTextBox(L"Fastboot Mode", g_app.fmtTitleBig, D2D1::RectF(x0, y, W - 44.0f, y + 36.0f), kColPixelRed);
    y += 48.0f;

    auto drawKv = [&](const std::wstring& k, const std::wstring& v, const D2D1_COLOR_F& vCol = kColWhite) {
        DrawTextBox(k + L" - ", g_app.fmtMono, D2D1::RectF(x0, y, x0 + 210.0f, y + 24.0f), kColAospLog);
        DrawTextBox(v, g_app.fmtMono, D2D1::RectF(x0 + 206.0f, y, W - 44.0f, y + 24.0f), vCol);
        y += 26.0f;
    };

    const std::wstring bootDesc = g_app.bootInfoValid
        ? (L"boot.vhdx v" + std::to_wstring(g_app.bootInfo.headerVersion) + L" (" +
           std::to_wstring(g_app.bootInfo.kernelSize / 1024u) + L" KiB kernel)")
        : L"missing / invalid";

    drawKv(L"Product revision",   L"openwsa_x86_64 (Android 15 QPR2)");
    drawKv(L"Bootloader version", L"openwsa-2.2.0-virtual");
    drawKv(L"Kernel image",       bootDesc);
    drawKv(L"Serial number",      L"OPENWSA0001");
    drawKv(L"Secure boot",        L"yes", kColPixelGreen);
    drawKv(L"Device state",       g_app.blState.locked ? L"locked" : L"unlocked",
           g_app.blState.locked ? kColPixelGreen : kColPixelRed);
    drawKv(L"Boot slot",          L"a");
    drawKv(L"Enter reason",       g_app.enterReason, kColAospInfo);

    // Subtle bottom hardware-key & fastboot TCP guide
    g_app.brush->SetColor(kColDivider);
    g_app.rt->DrawLine(D2D1::Point2F(x0, H - 56.0f), D2D1::Point2F(W - 44.0f, H - 56.0f), g_app.brush.Get(), 1.0f);
    DrawTextBox(L"fastboot -s tcp:127.0.0.1:5554  |  Volume Up/Down (↑/↓) + Power (Enter)",
                g_app.fmtMonoSmall, D2D1::RectF(x0, H - 46.0f, W - 44.0f, H - 16.0f), kColMuted);
}

void RenderAospListScreen(float W, float H,
                          const std::vector<std::wstring>& headerLines,
                          const D2D1_COLOR_F& headerCol,
                          const D2D1_COLOR_F& menuCol,
                          bool showApi) {
    const float x0 = 28.0f;
    float y = 22.0f;

    for (const auto& hl : headerLines) {
        DrawTextBox(hl, g_app.fmtHeader, D2D1::RectF(x0, y, W - 28.0f, y + 23.0f), headerCol);
        y += 23.0f;
    }

    y += 8.0f;
    g_app.brush->SetColor(menuCol);
    g_app.rt->DrawLine(D2D1::Point2F(0.0f, y), D2D1::Point2F(W, y), g_app.brush.Get(), 1.5f);
    y += 10.0f;

    const float rowH = g_app.items.size() > 9 ? 25.0f : 30.0f;
    for (size_t i = 0; i < g_app.items.size(); ++i) {
        const bool sel = (static_cast<int>(i) == g_app.selected);
        const bool hov = (static_cast<int>(i) == g_app.hovered);
        const D2D1_RECT_F rowRc = D2D1::RectF(0.0f, y, W, y + rowH);
        if (sel) {
            g_app.brush->SetColor(menuCol);
            g_app.rt->FillRectangle(rowRc, g_app.brush.Get());
        } else if (hov) {
            g_app.brush->SetColor(RgbF(22, 32, 42));
            g_app.rt->FillRectangle(rowRc, g_app.brush.Get());
        }
        DrawTextBox(g_app.items[i].label, g_app.fmtMenu,
                    D2D1::RectF(x0, y, W - 28.0f, y + rowH),
                    sel ? kColWhite : menuCol);
        g_app.hitZones.push_back({rowRc, static_cast<int>(i), 0});
        y += rowH;
    }

    y += 10.0f;
    g_app.brush->SetColor(kColDivider);
    g_app.rt->DrawLine(D2D1::Point2F(0.0f, y), D2D1::Point2F(W, y), g_app.brush.Get(), 1.0f);
    y += 10.0f;

    DrawConsoleTail(x0, y, W - 56.0f, (std::max)(40.0f, H - y - 16.0f), showApi);
}

void RenderConfirmUnlockScreen(float W, float H) {
    const float x0 = 44.0f;
    const bool unlocking = g_app.blState.locked;
    const D2D1_COLOR_F warnCol = unlocking ? kColPixelRed : kColPixelOrange;

    DrawWarningTriangle(68.0f, 64.0f, 22.0f, warnCol);
    DrawTextBox(unlocking ? L"Unlock bootloader?" : L"Lock bootloader?",
                g_app.fmtTitleBig, D2D1::RectF(108.0f, 44.0f, W - 44.0f, 84.0f), warnCol);

    const std::wstring body = unlocking
        ? L"If you unlock the bootloader, you will be able to install custom operating system software on OpenWSA.\n\n"
          L"A custom OS is not subject to the same level of testing as the original OS, and software integrity cannot be guaranteed.\n\n"
          L"To prevent unauthorized access to your personal data, unlocking the bootloader will also delete all personal data on OpenWSA (factory data reset)."
        : L"If you lock the bootloader, Verified Boot will strictly verify boot.vhdx against the stock signature.\n\n"
          L"Per Android CDD security requirements, locking the bootloader will also erase all user data (factory data reset).";

    DrawTextBox(body, g_app.fmtBody, D2D1::RectF(x0, 114.0f, W - 44.0f, 290.0f), kColAospLog);

    float y = 310.0f;
    for (size_t i = 0; i < g_app.items.size(); ++i) {
        const bool sel = (static_cast<int>(i) == g_app.selected);
        const D2D1_RECT_F rc = D2D1::RectF(x0, y, W - 44.0f, y + 46.0f);
        g_app.brush->SetColor(sel ? g_app.items[i].accent : RgbF(20, 22, 26));
        g_app.rt->FillRectangle(rc, g_app.brush.Get());
        g_app.brush->SetColor(sel ? g_app.items[i].accent : kColDivider);
        g_app.rt->DrawRectangle(rc, g_app.brush.Get(), 1.5f);
        DrawTextBox(g_app.items[i].label, g_app.fmtMenu,
                    D2D1::RectF(rc.left + 18.0f, rc.top, rc.right - 18.0f, rc.bottom),
                    sel ? kColBlack : kColWhite);
        g_app.hitZones.push_back({rc, static_cast<int>(i), 0});
        y += 58.0f;
    }

    DrawTextBox(L"Use Volume Up/Down (↑/↓) to choose, Power (Enter) to confirm.",
                g_app.fmtMonoSmall, D2D1::RectF(x0, H - 46.0f, W - 44.0f, H - 16.0f), kColMuted);
}

void RenderAvbRedScreen(float W, float H) {
    const float x0 = 44.0f;
    DrawWarningTriangle(68.0f, 64.0f, 22.0f, kColPixelRed);
    DrawTextBox(L"Your device is corrupt.", g_app.fmtTitleBig,
                D2D1::RectF(108.0f, 44.0f, W - 44.0f, 84.0f), kColPixelRed);

    std::wstring msg = L"It can't be trusted and will not boot.\n\n";
    if (!g_app.blState.lastBootError.empty()) {
        msg += g_app.blState.lastBootError;
    } else {
        msg += L"Bootloader is LOCKED, and boot.vhdx failed cryptographic verification.";
    }
    DrawTextBox(msg, g_app.fmtBody, D2D1::RectF(x0, 112.0f, W - 44.0f, 260.0f), kColAospLog);

    float y = 276.0f;
    for (size_t i = 0; i < g_app.items.size(); ++i) {
        const bool sel = (static_cast<int>(i) == g_app.selected);
        const D2D1_RECT_F rc = D2D1::RectF(x0, y, W - 44.0f, y + 40.0f);
        g_app.brush->SetColor(sel ? g_app.items[i].accent : RgbF(18, 20, 24));
        g_app.rt->FillRectangle(rc, g_app.brush.Get());
        DrawTextBox(g_app.items[i].label, g_app.fmtMenu,
                    D2D1::RectF(rc.left + 16.0f, rc.top, rc.right - 16.0f, rc.bottom),
                    sel ? kColBlack : kColWhite);
        g_app.hitZones.push_back({rc, static_cast<int>(i), 0});
        y += 48.0f;
    }
    DrawConsoleTail(x0, y + 12.0f, W - 88.0f, (std::max)(40.0f, H - y - 24.0f), false);
}

void RenderViewLogsScreen(float W, float H) {
    const float x0 = 24.0f;
    DrawTextBox(L"Android Recovery — Logs (↑/↓ scroll, Enter/Esc back)",
                g_app.fmtHeader, D2D1::RectF(x0, 16.0f, W - 24.0f, 42.0f), kColAospHeader);
    g_app.brush->SetColor(kColAospMenu);
    g_app.rt->DrawLine(D2D1::Point2F(0.0f, 46.0f), D2D1::Point2F(W, 46.0f), g_app.brush.Get(), 1.5f);

    const float lineH = 18.0f;
    const float yStart = 54.0f;
    const int visible = (std::max)(1, static_cast<int>((H - yStart - 16.0f) / lineH));
    const int maxScroll = (std::max)(0, static_cast<int>(g_app.viewerLines.size()) - visible);
    g_app.viewerScroll = std::clamp(g_app.viewerScroll, 0, maxScroll);

    float y = yStart;
    for (int i = 0; i < visible && (g_app.viewerScroll + i) < static_cast<int>(g_app.viewerLines.size()); ++i) {
        const auto& line = g_app.viewerLines[static_cast<size_t>(g_app.viewerScroll + i)];
        D2D1_COLOR_F col = kColAospLog;
        if (line.rfind(L"===", 0) == 0) col = kColAospInfo;
        else if (line.find(L"FAIL") != std::wstring::npos || line.find(L"ERROR") != std::wstring::npos || line.rfind(L"E:", 0) == 0) col = kColPixelRed;
        DrawTextBox(line, g_app.fmtMonoSmall, D2D1::RectF(x0, y, W - 24.0f, y + lineH), col);
        y += lineH;
    }
}

void RenderFrame() {
    if (!InitD2DResources() || !g_app.rt) return;

    g_app.hitZones.clear();
    const D2D1_SIZE_F sz = g_app.rt->GetSize();
    const float W = sz.width;
    const float H = sz.height;

    g_app.rt->BeginDraw();
    g_app.rt->Clear(kColBlack);

    switch (g_app.mode) {
    case ScreenMode::Bootloader:
        RenderBootloaderScreen(W, H);
        break;

    case ScreenMode::Recovery:
        RenderAospListScreen(
            W, H,
            {
                L"Android Recovery",
                L"openwsa/openwsa_x86_64/openwsa  |  15/AP4A.250205.002/user/release-keys",
                L"ADB Recovery/Sideload: adb connect 127.0.0.1:58526",
                L"Use volume up/down and power.",
            },
            kColAospHeader,
            kColAospMenu,
            true);
        break;

    case ScreenMode::Fastbootd:
        RenderAospListScreen(
            W, H,
            {
                L"fastbootd  (fastboot -s tcp:127.0.0.1:5554)",
                std::wstring(L"Product: openwsa_x86_64  |  Device state: ") + (g_app.blState.locked ? L"locked" : L"unlocked"),
                L"Active boot SHA-256: " + (g_app.bootInfoValid ? g_app.bootInfo.payloadSha256.substr(0, 24) + L"..." : L"(unavailable)"),
                L"Use volume up/down and power.",
            },
            kColPixelBlue,
            kColPixelBlue,
            false);
        break;

    case ScreenMode::ConfirmWipe:
        RenderAospListScreen(
            W, H,
            {
                L"Android Recovery",
                L"Wipe all user data?",
                L"  THIS CAN NOT BE UNDONE!",
                L"Use volume up/down and power.",
            },
            kColAospHeader,
            kColAospMenu,
            true);
        break;

    case ScreenMode::ConfirmUnlock:
        RenderConfirmUnlockScreen(W, H);
        break;

    case ScreenMode::AvbRed:
        RenderAvbRedScreen(W, H);
        break;

    case ScreenMode::AutoWipe:
        RenderAospListScreen(
            W, H,
            {
                L"Android Recovery",
                L"openwsa/openwsa_x86_64/openwsa",
                L"15/AP4A.250205.002/user/release-keys",
                L"Factory data reset in progress...",
            },
            kColAospHeader,
            kColAospMenu,
            true);
        break;

    case ScreenMode::ViewLogs:
        RenderViewLogsScreen(W, H);
        break;
    }

    const HRESULT hr = g_app.rt->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        g_app.brush.Reset();
        g_app.rt.Reset();
    }
}

void MoveSelection(int delta) {
    if (g_app.busy.load()) return;
    if (g_app.mode == ScreenMode::ViewLogs) {
        g_app.viewerScroll = (std::max)(0, g_app.viewerScroll + delta * 3);
        InvalidateRect(g_app.hwnd, nullptr, FALSE);
        return;
    }
    if (g_app.items.empty()) return;
    const int n = static_cast<int>(g_app.items.size());
    g_app.selected = (g_app.selected + delta % n + n) % n;
    InvalidateRect(g_app.hwnd, nullptr, FALSE);
}

void DipFromClient(HWND hwnd, int px, int py, float& outX, float& outY) {
    const UINT dpi = GetDpiForWindow(hwnd);
    const float scale = dpi > 0 ? static_cast<float>(dpi) / 96.0f : 1.0f;
    outX = static_cast<float>(px) / scale;
    outY = static_cast<float>(py) / scale;
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_SIZE:
        if (g_app.rt) {
            g_app.rt->Resize(D2D1::SizeU(LOWORD(lParam), HIWORD(lParam)));
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        BeginPaint(hwnd, &ps);
        RenderFrame();
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_KEYDOWN:
        switch (wParam) {
        case VK_UP:
        case VK_LEFT:
        case VK_VOLUME_UP:
            MoveSelection(-1);
            return 0;
        case VK_DOWN:
        case VK_RIGHT:
        case VK_VOLUME_DOWN:
            MoveSelection(+1);
            return 0;
        case VK_PRIOR:
            if (g_app.mode == ScreenMode::ViewLogs) { MoveSelection(-5); return 0; }
            break;
        case VK_NEXT:
            if (g_app.mode == ScreenMode::ViewLogs) { MoveSelection(+5); return 0; }
            break;
        case VK_RETURN:
        case VK_SPACE:
            if (g_app.mode == ScreenMode::ViewLogs) {
                ExecuteAction(ActionId::ReturnFromLogs);
            } else if (!g_app.items.empty()) {
                ExecuteAction(g_app.items[static_cast<size_t>(g_app.selected)].action);
            }
            return 0;
        case VK_ESCAPE:
            if (g_app.mode == ScreenMode::ViewLogs) {
                ExecuteAction(ActionId::ReturnFromLogs);
            } else if (g_app.mode == ScreenMode::ConfirmWipe || g_app.mode == ScreenMode::ConfirmUnlock) {
                RebuildMenuForMode(g_app.returnMode);
            }
            return 0;
        default:
            break;
        }
        break;

    case WM_MOUSEWHEEL: {
        const short delta = GET_WHEEL_DELTA_WPARAM(wParam);
        if (delta > 0) MoveSelection(-1);
        else if (delta < 0) MoveSelection(+1);
        return 0;
    }

    case WM_MOUSEMOVE: {
        if (g_app.busy.load()) return 0;
        float lx = 0, ly = 0;
        DipFromClient(hwnd, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), lx, ly);
        int newHover = -1;
        for (const auto& hz : g_app.hitZones) {
            if (lx >= hz.rect.left && lx <= hz.rect.right && ly >= hz.rect.top && ly <= hz.rect.bottom) {
                if (hz.special == 0) {
                    newHover = hz.index;
                }
                break;
            }
        }
        if (newHover != g_app.hovered) {
            g_app.hovered = newHover;
            if (newHover >= 0 && g_app.mode != ScreenMode::Bootloader) {
                g_app.selected = newHover;
            }
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }

    case WM_LBUTTONDOWN: {
        if (g_app.busy.load()) return 0;
        float lx = 0, ly = 0;
        DipFromClient(hwnd, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), lx, ly);
        for (const auto& hz : g_app.hitZones) {
            if (lx >= hz.rect.left && lx <= hz.rect.right && ly >= hz.rect.top && ly <= hz.rect.bottom) {
                if (hz.special == 1) {
                    MoveSelection(-1);
                } else if (hz.special == 2) {
                    MoveSelection(+1);
                } else if (hz.index >= 0 && hz.index < static_cast<int>(g_app.items.size())) {
                    g_app.selected = hz.index;
                    ExecuteAction(g_app.items[static_cast<size_t>(hz.index)].action);
                }
                return 0;
            }
        }
        return 0;
    }

    case kMsgWorkerUpdate:
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;

    case kMsgWorkerDone:
        if (lParam == 2) {
            RebuildMenuForMode(ScreenMode::Fastbootd);
        } else if (lParam == 3 && g_app.mode == ScreenMode::AvbRed) {
            RebuildMenuForMode(ScreenMode::Bootloader);
        } else if (lParam == 4) {
            RebuildMenuForMode(g_app.mode);
        } else {
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;

    case kMsgNetAction:
        if (wParam == 1) ExecuteAction(ActionId::RebootSystem);
        else if (wParam == 2) ExecuteAction(ActionId::RestartBootloader);
        else if (wParam == 3) ExecuteAction(ActionId::EnterRecovery);
        else if (wParam == 4) ExecuteAction(ActionId::EnterFastbootd);
        return 0;

    case kMsgAutoClose:
        DestroyWindow(hwnd);
        return 0;

    case WM_DWMCOLORIZATIONCOLORCHANGED:
    case WM_SETTINGCHANGE:
        if (msg == WM_DWMCOLORIZATIONCOLORCHANGED ||
            !lParam || _wcsicmp(reinterpret_cast<const wchar_t*>(lParam), L"ImmersiveColorSet") == 0) {
            const COLORREF acc = openwsa::brand::QueryWindowsAccentColor();
            const UINT dpi = GetDpiForWindow(hwnd);
            const UINT useDpi = dpi ? dpi : 96;
            if (HICON ns = openwsa::brand::CreateBrandHIcon(GetSystemMetricsForDpi(SM_CXSMICON, useDpi), acc)) {
                SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(ns));
                if (g_app.hIconSmall) DestroyIcon(g_app.hIconSmall);
                g_app.hIconSmall = ns;
            }
            if (HICON nb = openwsa::brand::CreateBrandHIcon(GetSystemMetricsForDpi(SM_CXICON, useDpi), acc)) {
                SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(nb));
                if (g_app.hIconBig) DestroyIcon(g_app.hIconBig);
                g_app.hIconBig = nb;
            }
        }
        return 0;

    case WM_DESTROY:
        if (g_app.hIconSmall) { DestroyIcon(g_app.hIconSmall); g_app.hIconSmall = nullptr; }
        if (g_app.hIconBig) { DestroyIcon(g_app.hIconBig); g_app.hIconBig = nullptr; }
        g_app.brush.Reset();
        g_app.rt.Reset();
        PostQuitMessage(0);
        return 0;

    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// =========================================================================
// CLI Subcommands (preserved 100% compatible with existing tests & scripts)
// =========================================================================
void WriteCliLine(const std::wstring& s) {
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (hOut && hOut != INVALID_HANDLE_VALUE) {
        DWORD mode = 0;
        if (GetConsoleMode(hOut, &mode)) {
            std::wstring nl = s + L"\r\n";
            DWORD written = 0;
            WriteConsoleW(hOut, nl.c_str(), static_cast<DWORD>(nl.size()), &written, nullptr);
            return;
        }
    }
    int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    std::string utf8(n > 0 ? static_cast<size_t>(n) : 0, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), utf8.data(), n, nullptr, nullptr);
    utf8 += "\n";
    DWORD written = 0;
    if (hOut && hOut != INVALID_HANDLE_VALUE) {
        WriteFile(hOut, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    }
}

int RunCli(const std::wstring& cmd, const std::wstring& arg) {
    AttachConsole(ATTACH_PARENT_PROCESS);
    RefreshBootState();

    if (cmd == L"status") {
        WriteCliLine(L"device_state=" + std::wstring(g_app.blState.locked ? L"locked" : L"unlocked"));
        WriteCliLine(L"oem_unlock_allowed=" + std::wstring(g_app.blState.oemUnlockAllowed ? L"1" : L"0"));
        WriteCliLine(L"stock_boot_sha256=" + g_app.blState.stockBootSha256);
        WriteCliLine(L"active_boot_sha256=" + (g_app.bootInfoValid ? g_app.bootInfo.payloadSha256 : L"invalid"));
        return 0;
    }
    if (cmd == L"unlock") {
        g_app.blState.locked = false;
        g_app.blState.lastBootError.clear();
        if (!SaveBootloaderState(g_app.blState)) {
            WriteCliLine(L"ERROR: SaveBootloaderState failed");
            return 1;
        }
        WriteCliLine(L"OK: Bootloader UNLOCKED");
        return 0;
    }
    if (cmd == L"lock") {
        g_app.blState.locked = true;
        g_app.blState.lastBootError.clear();
        if (!SaveBootloaderState(g_app.blState)) {
            WriteCliLine(L"ERROR: SaveBootloaderState failed");
            return 1;
        }
        WriteCliLine(L"OK: Bootloader LOCKED");
        return 0;
    }
    if (cmd == L"flash-boot") {
        if (arg.empty()) {
            WriteCliLine(L"ERROR: missing boot.img path");
            return 2;
        }
        if (g_app.blState.locked) {
            WriteCliLine(L"ERROR: Bootloader is LOCKED");
            return 3;
        }
        ShutdownWsaAndWaitVmExit(12000);
        const std::wstring bootVhdx = (std::filesystem::path(g_app.wsaDir) / L"boot.vhdx").wstring();
        BootImageInfo info{};
        std::wstring err;
        if (!FlashBootImageToVhdx(arg, bootVhdx, &info, &err)) {
            WriteCliLine(L"ERROR: " + err);
            return 4;
        }
        g_app.blState.activeBootSha256 = info.payloadSha256;
        g_app.blState.activeKernelSha256 = info.kernelSha256;
        SaveBootloaderState(g_app.blState);
        WriteCliLine(L"OK: Flashed boot.vhdx sha=" + info.payloadSha256);
        return 0;
    }
    if (cmd == L"restore-stock") {
        ShutdownWsaAndWaitVmExit(12000);
        const std::wstring stock = g_app.blState.stockBootBackupPath.empty()
            ? (std::filesystem::path(kBootCacheDir) / L"boot.stock.vhdx").wstring()
            : g_app.blState.stockBootBackupPath;
        const std::wstring bootVhdx = (std::filesystem::path(g_app.wsaDir) / L"boot.vhdx").wstring();
        if (!CopyFileW(stock.c_str(), bootVhdx.c_str(), FALSE)) {
            WriteCliLine(L"ERROR: CopyFileW failed err=" + std::to_wstring(GetLastError()));
            return 5;
        }
        g_app.blState.activeBootSha256 = g_app.blState.stockBootSha256;
        g_app.blState.lastBootError.clear();
        SaveBootloaderState(g_app.blState);
        WriteCliLine(L"OK: Restored stock boot.vhdx");
        return 0;
    }
    if (cmd == L"flash-zip") {
        if (arg.empty()) { WriteCliLine(L"ERROR: missing rom.zip path"); return 2; }
        if (g_app.blState.locked) { WriteCliLine(L"ERROR: Bootloader is LOCKED"); return 3; }
        ShutdownWsaAndWaitVmExit(12000);
        std::wstring err;
        const auto res = FlashRomZipPackage(g_app.wsaDir, arg, g_app.blState, [](const std::wstring& s) { WriteCliLine(s); }, nullptr, &err);
        if (!res.ok) { WriteCliLine(L"ERROR: " + err); return 4; }
        WriteCliLine(L"OK: Flashed ROM zip (" + std::to_wstring(res.flashedPartitions.size()) + L" partition(s))");
        return 0;
    }
    if (cmd == L"flash-part") {
        const size_t eq = arg.find(L'=');
        if (eq == std::wstring::npos || eq == 0 || eq + 1 >= arg.size()) {
            WriteCliLine(L"ERROR: expected partition=filepath");
            return 2;
        }
        if (g_app.blState.locked) { WriteCliLine(L"ERROR: Bootloader is LOCKED"); return 3; }
        ShutdownWsaAndWaitVmExit(12000);
        std::wstring err;
        const bool ok = FlashSinglePartition(g_app.wsaDir, arg.substr(0, eq), arg.substr(eq + 1), g_app.blState, true, [](const std::wstring& s) { WriteCliLine(s); }, nullptr, &err);
        if (!ok) { WriteCliLine(L"ERROR: " + err); return 4; }
        WriteCliLine(L"OK: Flashed partition " + arg.substr(0, eq));
        return 0;
    }
    if (cmd == L"rollback") {
        ShutdownWsaAndWaitVmExit(12000);
        std::wstring err;
        if (!RestoreLastRollback(g_app.wsaDir, g_app.blState, [](const std::wstring& s) { WriteCliLine(s); }, nullptr, &err)) {
            WriteCliLine(L"ERROR: " + err);
            return 5;
        }
        WriteCliLine(L"OK: Rollback restored");
        return 0;
    }
    if (cmd == L"convert-vhdx") {
        const size_t eq = arg.find(L'=');
        if (eq == std::wstring::npos || eq == 0 || eq + 1 >= arg.size()) {
            WriteCliLine(L"ERROR: expected src.img=dst.vhdx");
            return 2;
        }
        std::wstring err;
        if (!ConvertImageToDynamicVhdx(arg.substr(0, eq), arg.substr(eq + 1), [](const std::wstring& s) { WriteCliLine(s); }, nullptr, &err)) {
            WriteCliLine(L"ERROR: " + err);
            return 6;
        }
        WriteCliLine(L"OK: Converted to dynamic VHDX");
        return 0;
    }
    if (cmd == L"sync-brand-icon") {
        COLORREF acc = openwsa::brand::QueryWindowsAccentColor();
        if (!arg.empty()) {
            unsigned int hex = 0;
            if (swscanf_s(arg.c_str(), L"%x", &hex) == 1) {
                acc = openwsa::brand::NormalizeBrandAccent(
                    static_cast<uint8_t>((hex >> 16) & 0xFFu),
                    static_cast<uint8_t>((hex >> 8) & 0xFFu),
                    static_cast<uint8_t>(hex & 0xFFu));
            }
        }
        openwsa::brand::SyncOnDiskBrandIcons(g_app.wsaDir, acc, true, true);
        WriteCliLine(L"OK: Synced brand icons for accent=#" + [&]() {
            wchar_t b[16]{};
            swprintf_s(b, L"%02X%02X%02X", GetRValue(acc), GetGValue(acc), GetBValue(acc));
            return std::wstring(b);
        }());
        return 0;
    }
    if (cmd == L"self-test") {
        if (!InitD2DResources()) {
            WriteCliLine(L"ERROR: Direct2D / DirectWrite factory init failed");
            return 10;
        }
        WriteCliLine(L"OpenWsaRecovery Direct2D/AOSP self-test OK (wsaDir=" + g_app.wsaDir +
                     L", locked=" + std::to_wstring(g_app.blState.locked ? 1 : 0) +
                     L", bootValid=" + std::to_wstring(g_app.bootInfoValid ? 1 : 0) + L")");
        return 0;
    }

    WriteCliLine(L"Usage: OpenWsaRecovery.exe [--mode bootloader|recovery|fastbootd|bl-error|wipe-data] [--reason <text>] [--cli status|unlock|lock|flash-boot <img>|restore-stock|self-test]");
    return 1;
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int nShow) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    g_app.wsaDir = ResolveWsaDir();

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::wstring modeStr = L"bootloader";
    std::wstring cliCmd;
    std::wstring cliArg;

    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        if (a == L"--mode" && i + 1 < argc) {
            modeStr = argv[++i];
        } else if (a == L"--reason" && i + 1 < argc) {
            g_app.enterReason = argv[++i];
        } else if (a == L"--cli" && i + 1 < argc) {
            cliCmd = argv[++i];
            if (i + 1 < argc && argv[i + 1][0] != L'-') {
                cliArg = argv[++i];
            }
        }
    }
    if (argv) LocalFree(argv);

    if (!cliCmd.empty()) {
        return RunCli(cliCmd, cliArg);
    }

    RefreshBootState();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    wc.lpszClassName = L"OpenWsaRecoveryD2DWindow";
    RegisterClassExW(&wc);

    const HMONITOR mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);

    UINT dpi = 96;
    if (HWND desk = GetDesktopWindow()) {
        const UINT d = GetDpiForWindow(desk);
        if (d > 0) dpi = d;
    }
    const int cw = static_cast<int>(std::lround(kLogicalW * static_cast<float>(dpi) / 96.0f));
    const int ch = static_cast<int>(std::lround(kLogicalH * static_cast<float>(dpi) / 96.0f));
    RECT wr{0, 0, cw, ch};
    AdjustWindowRectExForDpi(&wr, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi);
    const int ww = wr.right - wr.left;
    const int wh = wr.bottom - wr.top;
    const int wx = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - ww) / 2;
    const int wy = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - wh) / 2;

    const std::wstring title =
        (modeStr == L"recovery" || modeStr == L"wipe-data") ? L"Android Recovery — OpenWSA" :
        (modeStr == L"fastbootd")                           ? L"fastbootd — OpenWSA" :
        (modeStr == L"bl-error")                            ? L"Verified Boot — OpenWSA" :
                                                              L"Fastboot Mode — OpenWSA";

    g_app.hwnd = CreateWindowExW(
        0,
        wc.lpszClassName,
        title.c_str(),
        WS_OVERLAPPEDWINDOW,
        wx, wy, ww, wh,
        nullptr, nullptr, hInst, nullptr);
    if (!g_app.hwnd) {
        return 1;
    }

    // Immersive Dark Mode + pure #000000 caption bar so there is ZERO jarring white titlebar!
    const BOOL dark = TRUE;
    DwmSetWindowAttribute(g_app.hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
    const COLORREF pureBlack = RGB(0, 0, 0);
    DwmSetWindowAttribute(g_app.hwnd, DWMWA_CAPTION_COLOR, &pureBlack, sizeof(pureBlack));
    const COLORREF darkBorder = RGB(36, 38, 44);
    DwmSetWindowAttribute(g_app.hwnd, DWMWA_BORDER_COLOR, &darkBorder, sizeof(darkBorder));

    // Dynamic theme-accent OpenWSA brand icon for titlebar & taskbar
    {
        const COLORREF acc = openwsa::brand::QueryWindowsAccentColor();
        g_app.hIconSmall = openwsa::brand::CreateBrandHIcon(GetSystemMetricsForDpi(SM_CXSMICON, dpi), acc);
        g_app.hIconBig = openwsa::brand::CreateBrandHIcon(GetSystemMetricsForDpi(SM_CXICON, dpi), acc);
        if (g_app.hIconSmall) SendMessageW(g_app.hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(g_app.hIconSmall));
        if (g_app.hIconBig) SendMessageW(g_app.hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(g_app.hIconBig));
    }

    if (modeStr == L"recovery") {
        AppendLog(L"Android Recovery initialized.");
        RebuildMenuForMode(ScreenMode::Recovery);
    } else if (modeStr == L"fastbootd") {
        AppendLog(L"Entered userspace fastbootd.");
        RebuildMenuForMode(ScreenMode::Fastbootd);
    } else if (modeStr == L"bl-error") {
        AppendLog(L"E: AVB 2.0 verification failed on locked bootloader.");
        RebuildMenuForMode(ScreenMode::AvbRed);
    } else if (modeStr == L"wipe-data") {
        RebuildMenuForMode(ScreenMode::AutoWipe);
    } else {
        RebuildMenuForMode(ScreenMode::Bootloader);
    }

    ShowWindow(g_app.hwnd, nShow);
    SetForegroundWindow(g_app.hwnd);
    UpdateWindow(g_app.hwnd);

    if (g_app.mode == ScreenMode::AutoWipe) {
        RunWipeWorker(true);
    }

    // Start standard AOSP Fastboot-over-TCP (127.0.0.1:5554) + ADB Recovery/Sideload TCP (127.0.0.1:58526)
    {
        openwsa::recovery::RecoveryNetCallbacks netCb{};
        netCb.getMode = []() {
            switch (g_app.mode) {
            case ScreenMode::Bootloader: return openwsa::recovery::NetServerMode::Bootloader;
            case ScreenMode::Fastbootd:  return openwsa::recovery::NetServerMode::Fastbootd;
            case ScreenMode::Recovery:   return openwsa::recovery::NetServerMode::Recovery;
            default:                     return openwsa::recovery::NetServerMode::Offline;
            }
        };
        netCb.isLocked = []() { return g_app.blState.locked; };
        netCb.isOemUnlockAllowed = []() { return g_app.blState.oemUnlockAllowed; };
        netCb.getWsaDir = []() { return g_app.wsaDir; };
        netCb.log = [](const std::wstring& s) { AppendLog(s); };
        netCb.setProgress = [](float p) {
            g_app.progress.store(std::clamp(p, 0.0f, 1.0f));
            if (g_app.hwnd) PostMessageW(g_app.hwnd, kMsgWorkerUpdate, 0, 0);
        };
        netCb.setBusy = [](bool busy, const std::wstring& headline) {
            g_app.busy.store(busy);
            if (!headline.empty()) g_app.busyHeadline = headline;
            if (g_app.hwnd) PostMessageW(g_app.hwnd, kMsgWorkerUpdate, 0, 0);
        };
        netCb.onFlashPartition = [](const std::wstring& part, const std::wstring& tempFile, std::wstring& errOut) -> bool {
            if (!ShutdownWsaAndWaitVmExit(15000)) {
                errOut = L"VM still active";
                return false;
            }
            if (part == L"rom" || part == L"update") {
                const auto res = FlashRomZipPackage(g_app.wsaDir, tempFile, g_app.blState, [](const std::wstring& s) { AppendLog(s); }, nullptr, &errOut);
                if (res.ok) { RefreshBootState(); if (g_app.hwnd) PostMessageW(g_app.hwnd, kMsgWorkerDone, 1, 4); }
                return res.ok;
            }
            const bool ok = FlashSinglePartition(g_app.wsaDir, part, tempFile, g_app.blState, true, [](const std::wstring& s) { AppendLog(s); }, nullptr, &errOut);
            if (ok) { RefreshBootState(); if (g_app.hwnd) PostMessageW(g_app.hwnd, kMsgWorkerDone, 1, 4); }
            return ok;
        };
        netCb.onSideloadFile = [](const std::wstring& tempFile, std::wstring& errOut) -> bool {
            if (g_app.blState.locked) {
                errOut = L"Bootloader is LOCKED; unlock in fastbootd first";
                return false;
            }
            if (!ShutdownWsaAndWaitVmExit(15000)) {
                errOut = L"VM still active";
                return false;
            }
            const auto res = FlashRomZipPackage(g_app.wsaDir, tempFile, g_app.blState, [](const std::wstring& s) { AppendLog(s); }, nullptr, &errOut);
            if (res.ok) { RefreshBootState(); if (g_app.hwnd) PostMessageW(g_app.hwnd, kMsgWorkerDone, 1, 4); }
            return res.ok;
        };
        netCb.onEraseUserdata = [](std::wstring& errOut) -> bool {
            if (!ShutdownWsaAndWaitVmExit(15000)) { errOut = L"VM still active"; return false; }
            const std::wstring lc = ResolveLocalCacheDir();
            if (lc.empty()) { errOut = L"LocalCache not found"; return false; }
            return PerformFactoryReset(
                (std::filesystem::path(lc) / L"userdata.vhdx").wstring(),
                (std::filesystem::path(lc) / L"metadata.vhdx").wstring(),
                &errOut);
        };
        netCb.onSetLockState = [](bool targetLocked, std::wstring& errOut) -> bool {
            if (!ShutdownWsaAndWaitVmExit(15000)) { errOut = L"VM still active"; return false; }
            const std::wstring lc = ResolveLocalCacheDir();
            if (!lc.empty()) {
                std::wstring wipeErr;
                PerformFactoryReset(
                    (std::filesystem::path(lc) / L"userdata.vhdx").wstring(),
                    (std::filesystem::path(lc) / L"metadata.vhdx").wstring(),
                    &wipeErr);
            }
            g_app.blState.locked = targetLocked;
            g_app.blState.lastBootError.clear();
            if (!SaveBootloaderState(g_app.blState)) { errOut = L"SaveBootloaderState failed"; return false; }
            RefreshBootState();
            if (g_app.hwnd) PostMessageW(g_app.hwnd, kMsgWorkerDone, 1, 4);
            return true;
        };
        netCb.onRebootRequest = [](const std::wstring& target) {
            if (!g_app.hwnd) return;
            WPARAM wp = 1;
            if (target == L"bootloader") wp = 2;
            else if (target == L"recovery") wp = 3;
            else if (target == L"fastboot") wp = 4;
            PostMessageW(g_app.hwnd, kMsgNetAction, wp, 0);
        };
        g_netServer.Start(std::move(netCb));
    }

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    g_netServer.Stop();
    return 0;
}
