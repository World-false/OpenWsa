#pragma once

#include <Windows.h>
#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <string>
#include <vector>

namespace openwsa::common {

inline constexpr const wchar_t* kLegacyWsaPfn =
    L"MicrosoftCorporationII.WindowsSubsystemForAndroid_8wekyb3d8bbwe";
inline constexpr const wchar_t* kOpenWsaPackageNamePrefix =
    L"OpenWsa.AndroidSubsystem_";
inline constexpr const wchar_t* kWsaSettingsRegSubkey =
    L"Software\\Microsoft\\WSA";
inline constexpr const wchar_t* kCustomDataDirRegValue =
    L"CustomDataStorageDir";

// Resolves the active OpenWSA Package Family Name dynamically:
//   1. GetCurrentPackageFamilyName() when running with MSIX package identity (works for BOTH
//      OpenWsa.AndroidSubsystem_* and legacy MicrosoftCorporationII.WindowsSubsystemForAndroid_8wekyb3d8bbwe).
//   2. Scans %LOCALAPPDATA%\Packages\ for an existing OpenWsa.AndroidSubsystem_* data folder.
//   3. Falls back to legacy MicrosoftCorporationII.WindowsSubsystemForAndroid_8wekyb3d8bbwe.
inline std::wstring ResolveActivePackageFamilyName() {
    using FnGetCurrentPfn = LONG(WINAPI*)(UINT32*, PWSTR);
    if (HMODULE k32 = GetModuleHandleW(L"kernel32.dll")) {
        if (auto fn = reinterpret_cast<FnGetCurrentPfn>(GetProcAddress(k32, "GetCurrentPackageFamilyName"))) {
            UINT32 len = 0;
            if (fn(&len, nullptr) == ERROR_INSUFFICIENT_BUFFER && len > 1 && len < 260) {
                std::wstring pfn(len - 1, L'\0');
                if (fn(&len, pfn.data()) == ERROR_SUCCESS && !pfn.empty()) {
                    return pfn;
                }
            }
        }
    }

    wchar_t localAppData[MAX_PATH]{};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        std::error_code ec;
        const std::filesystem::path pkgsDir = std::filesystem::path(localAppData) / L"Packages";
        if (std::filesystem::exists(pkgsDir, ec)) {
            for (const auto& entry : std::filesystem::directory_iterator(pkgsDir, ec)) {
                if (!entry.is_directory(ec)) continue;
                const std::wstring name = entry.path().filename().wstring();
                if (name.rfind(kOpenWsaPackageNamePrefix, 0) == 0) {
                    return name;
                }
            }
        }
    }

    return kLegacyWsaPfn;
}

inline std::filesystem::path ResolvePackageRootDataDir() {
    const std::wstring pfn = ResolveActivePackageFamilyName();
    wchar_t localAppData[MAX_PATH]{};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        return std::filesystem::path(L"C:\\Users\\Default\\AppData\\Local\\Packages") / pfn;
    }
    const std::wstring lad(localAppData, n);
    const std::wstring pkgSuffix = std::wstring(L"Packages\\") + pfn;
    const size_t pos = lad.find(pkgSuffix);
    if (pos != std::wstring::npos) {
        // Already running under packaged LocalAppData redirection.
        return std::filesystem::path(lad.substr(0, pos + pkgSuffix.size()));
    }
    return std::filesystem::path(lad) / pkgSuffix;
}

inline std::wstring NormalizeStorageDirPath(std::wstring dir) {
    while (!dir.empty() && (dir.front() == L' ' || dir.front() == L'\t' || dir.front() == L'"')) {
        dir.erase(dir.begin());
    }
    while (!dir.empty() && (dir.back() == L' ' || dir.back() == L'\t' || dir.back() == L'"')) {
        dir.pop_back();
    }
    for (auto& ch : dir) {
        if (ch == L'/') ch = L'\\';
    }
    while (dir.size() > 3 && dir.back() == L'\\') {
        dir.pop_back();
    }
    return dir;
}

inline bool SameStorageDirPath(const std::wstring& a, const std::wstring& b) {
    std::wstring na = NormalizeStorageDirPath(a);
    std::wstring nb = NormalizeStorageDirPath(b);
    if (na.size() != nb.size()) return false;
    for (size_t i = 0; i < na.size(); ++i) {
        if (std::towlower(na[i]) != std::towlower(nb[i])) return false;
    }
    return true;
}

inline std::filesystem::path ResolveInstallRootFromModule() {
    wchar_t exeBuf[MAX_PATH]{};
    const DWORD n = GetModuleFileNameW(nullptr, exeBuf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        return {};
    }
    auto isInstallRoot = [](const std::filesystem::path& p) -> bool {
        std::error_code ec;
        return std::filesystem::exists(p / L"boot.vhdx", ec) ||
               std::filesystem::exists(p / L"AppxManifest.xml", ec) ||
               std::filesystem::exists(p / L"Images", ec) ||
               std::filesystem::exists(p / L"WsaClient", ec);
    };
    const std::filesystem::path dir = std::filesystem::path(exeBuf).parent_path();
    if (isInstallRoot(dir)) {
        return dir;
    }
    if (dir.has_parent_path() && isInstallRoot(dir.parent_path())) {
        return dir.parent_path();
    }
    return {};
}

inline std::filesystem::path ResolveDefaultLocalCacheDir() {
    const std::filesystem::path installRoot = ResolveInstallRootFromModule();
    if (!installRoot.empty()) {
        const std::filesystem::path portableDir = installRoot / L"UserData";
        std::error_code ec;
        if (std::filesystem::exists(portableDir, ec) && !ec) {
            return portableDir;
        }
        std::filesystem::create_directories(portableDir, ec);
        if (!ec) {
            return portableDir;
        }
    }
    return ResolvePackageRootDataDir() / L"LocalCache";
}

inline std::wstring ReadCustomDataStorageDir() {
    wchar_t buf[1024]{};
    DWORD bytes = sizeof(buf);
    const LSTATUS st = RegGetValueW(
        HKEY_CURRENT_USER,
        kWsaSettingsRegSubkey,
        kCustomDataDirRegValue,
        RRF_RT_REG_SZ,
        nullptr,
        buf,
        &bytes);
    if (st != ERROR_SUCCESS || bytes < sizeof(wchar_t)) {
        return {};
    }
    return NormalizeStorageDirPath(std::wstring(buf));
}

inline std::filesystem::path ResolveActiveDataStorageDir() {
    const std::wstring custom = ReadCustomDataStorageDir();
    if (!custom.empty()) {
        return std::filesystem::path(custom);
    }
    return ResolveDefaultLocalCacheDir();
}

inline bool WriteCustomDataStorageDir(const std::wstring& customDir) {
    const std::wstring normalized = NormalizeStorageDirPath(customDir);
    const std::wstring defDir = ResolveDefaultLocalCacheDir().wstring();
    if (normalized.empty() || SameStorageDirPath(normalized, defDir)) {
        HKEY hKey = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, kWsaSettingsRegSubkey, 0, KEY_SET_VALUE, &hKey) == ERROR_SUCCESS) {
            RegDeleteValueW(hKey, kCustomDataDirRegValue);
            RegCloseKey(hKey);
        }
        return true;
    }
    HKEY hKey = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kWsaSettingsRegSubkey, 0, nullptr, 0,
                        KEY_SET_VALUE, nullptr, &hKey, nullptr) != ERROR_SUCCESS) {
        return false;
    }
    const DWORD bytes = static_cast<DWORD>((normalized.size() + 1) * sizeof(wchar_t));
    const LSTATUS st = RegSetValueExW(
        hKey,
        kCustomDataDirRegValue,
        0,
        REG_SZ,
        reinterpret_cast<const BYTE*>(normalized.c_str()),
        bytes);
    RegCloseKey(hKey);
    return st == ERROR_SUCCESS;
}

// Safely migrates userdata.vhdx / metadata.vhdx (and legacy .2.vhdx) from srcDir to dstDir.
// Cross-drive safe: copies to .migrating temp file -> verifies size -> renames -> deletes originals
// ONLY after every disk succeeds. Fails cleanly if any disk is still locked by a running VM.
inline bool MigrateDataDisksToDir(
    const std::filesystem::path& srcDir,
    const std::filesystem::path& dstDir,
    std::wstring& errOut) {
    errOut.clear();
    const std::wstring srcNorm = NormalizeStorageDirPath(srcDir.wstring());
    const std::wstring dstNorm = NormalizeStorageDirPath(dstDir.wstring());
    if (dstNorm.empty()) {
        errOut = L"目标目录无效。";
        return false;
    }
    if (SameStorageDirPath(srcNorm, dstNorm)) {
        return true;
    }

    std::error_code ec;
    std::filesystem::create_directories(dstDir, ec);
    if (ec) {
        errOut = L"无法创建目标目录，请检查磁盘权限或路径是否有效。";
        return false;
    }

    static constexpr const wchar_t* kDiskNames[] = {
        L"userdata.vhdx",
        L"metadata.vhdx",
        L"userdata.2.vhdx",
        L"metadata.2.vhdx",
    };

    struct PendingMove {
        std::filesystem::path src;
        std::filesystem::path tmp;
        std::filesystem::path dst;
        uint64_t size = 0;
    };
    std::vector<PendingMove> moves;

    for (const wchar_t* name : kDiskNames) {
        const std::filesystem::path s = srcDir / name;
        if (!std::filesystem::exists(s, ec) || ec) continue;
        const std::filesystem::path d = dstDir / name;
        if (std::filesystem::exists(d, ec) && !ec) {
            // Destination already contains this disk; keep destination intact and skip overwriting.
            continue;
        }
        // Probe exclusive access to make sure Hyper-V / WsaService is not holding the VHDX open.
        HANDLE hProbe = CreateFileW(
            s.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            0,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (hProbe == INVALID_HANDLE_VALUE) {
            const DWORD lastErr = GetLastError();
            if (lastErr == ERROR_SHARING_VIOLATION || lastErr == ERROR_LOCK_VIOLATION) {
                errOut = L"虚拟磁盘正被占用，请先关闭 OpenWsa 子系统后再更改存储位置。";
            } else {
                errOut = L"无法读取原虚拟磁盘（错误码 " + std::to_wstring(lastErr) + L"）。";
            }
            return false;
        }
        LARGE_INTEGER li{};
        GetFileSizeEx(hProbe, &li);
        CloseHandle(hProbe);

        PendingMove pm{};
        pm.src = s;
        pm.tmp = dstDir / (std::wstring(name) + L".migrating");
        pm.dst = d;
        pm.size = static_cast<uint64_t>(li.QuadPart);
        moves.push_back(std::move(pm));
    }

    auto cleanupTemps = [&]() {
        for (const auto& m : moves) {
            std::error_code rmEc;
            std::filesystem::remove(m.tmp, rmEc);
        }
    };

    // Phase 1: Copy each disk to .migrating and verify exact byte size.
    for (const auto& m : moves) {
        std::error_code rmEc;
        std::filesystem::remove(m.tmp, rmEc);
        if (!CopyFileW(m.src.c_str(), m.tmp.c_str(), FALSE)) {
            const DWORD lastErr = GetLastError();
            cleanupTemps();
            if (lastErr == ERROR_DISK_FULL || lastErr == ERROR_HANDLE_DISK_FULL) {
                errOut = L"目标磁盘空间不足，迁移已中止（原数据未受影响）。";
            } else {
                errOut = L"复制虚拟磁盘失败（错误码 " + std::to_wstring(lastErr) + L"），原数据未受影响。";
            }
            return false;
        }
        std::error_code szEc;
        const uint64_t copiedSize = std::filesystem::file_size(m.tmp, szEc);
        if (szEc || copiedSize != m.size) {
            cleanupTemps();
            errOut = L"迁移校验失败：目标文件大小不一致，已回滚（原数据未受影响）。";
            return false;
        }
    }

    // Phase 2: Rename verified .migrating files into final names.
    for (const auto& m : moves) {
        if (!MoveFileExW(m.tmp.c_str(), m.dst.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            const DWORD lastErr = GetLastError();
            cleanupTemps();
            errOut = L"重命名目标磁盘失败（错误码 " + std::to_wstring(lastErr) + L"）。";
            return false;
        }
    }

    // Phase 3: Remove original disks only after all destination disks are verified and in place.
    for (const auto& m : moves) {
        std::error_code rmEc;
        std::filesystem::remove(m.src, rmEc);
    }

    return true;
}

} // namespace openwsa::common
