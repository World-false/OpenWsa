#include "BootloaderState.h"
#include "OpenWsaPackagePaths.h"

#include <bcrypt.h>
#include <comdef.h>
#include <sddl.h>
#include <taskschd.h>
#include <userenv.h>
#include <wtsapi32.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "taskschd.lib")
#pragma comment(lib, "wtsapi32.lib")
#pragma comment(lib, "userenv.lib")

namespace openwsa::boot {

namespace {

constexpr GUID kVhdxGuidBat = {
    0x2dc27766, 0xf623, 0x4200, {0x9d, 0x64, 0x11, 0x5e, 0x9b, 0xfd, 0x4a, 0x08}
};
constexpr GUID kVhdxGuidMetadata = {
    0x8b7ca206, 0x4790, 0x4b9a, {0xb8, 0xfe, 0x57, 0x5f, 0x05, 0x0f, 0x88, 0x6e}
};
constexpr GUID kVhdxMetaFileParams = {
    0xcaa16737, 0xfa36, 0x4d43, {0xb3, 0xb6, 0x33, 0xf0, 0xaa, 0x44, 0xe7, 0x6b}
};
constexpr GUID kVhdxMetaVirtualSize = {
    0x2fa54224, 0xcd1b, 0x4876, {0xb2, 0x11, 0x5d, 0xbe, 0xd8, 0x3b, 0xf4, 0xb8}
};
constexpr GUID kVhdxMetaLogicalSectorSize = {
    0x8141bf1d, 0xa96f, 0x4709, {0xba, 0x47, 0xf2, 0x33, 0xa8, 0xfa, 0xab, 0x5f}
};

constexpr uint32_t kBootV3PageSize = 4096u;
constexpr uint32_t kMaxKernelBytes = 64u * 1024u * 1024u;
constexpr uint32_t kMaxRamdiskBytes = 32u * 1024u * 1024u;

#pragma pack(push, 1)
struct VhdxRegionHeader {
    char signature[4];   // "regi"
    uint32_t checksum;
    uint32_t entryCount;
    uint32_t reserved;
};
struct VhdxRegionEntry {
    GUID guid;
    uint64_t fileOffset;
    uint32_t length;
    uint32_t required;
};
struct VhdxMetadataHeader {
    char signature[8];   // "metadata"
    uint16_t reserved;
    uint16_t entryCount;
    uint32_t reserved2[5];
};
struct VhdxMetadataEntry {
    GUID itemId;
    uint32_t offset;
    uint32_t length;
    uint32_t flags;
    uint32_t reserved;
};
struct BootImgHeaderV3 {
    char magic[8];
    uint32_t kernelSize;
    uint32_t ramdiskSize;
    uint32_t osVersion;
    uint32_t headerSize;
    uint32_t reserved[4];
    uint32_t headerVersion;
    char cmdline[1536];
};
#pragma pack(pop)
static_assert(sizeof(BootImgHeaderV3) == 1580, "BootImgHeaderV3 size mismatch");

uint32_t AlignUp32(uint32_t v, uint32_t align) noexcept {
    return (v + align - 1u) & ~(align - 1u);
}

uint64_t AlignUp64(uint64_t v, uint64_t align) noexcept {
    return (v + align - 1ull) & ~(align - 1ull);
}

std::string WideToUtf8(const std::wstring& ws) {
    if (ws.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string JsonEscape(const std::string& in) {
    std::string out;
    out.reserve(in.size() + 16);
    for (char c : in) {
        switch (c) {
        case '\\': out += "\\\\"; break;
        case '"':  out += "\\\""; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:   out.push_back(c); break;
        }
    }
    return out;
}

bool ExtractJsonString(const std::string& json, const char* key, std::string& outVal) {
    const std::string pat = std::string("\"") + key + "\"";
    size_t pos = json.find(pat);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + pat.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n')) ++pos;
    if (pos >= json.size() || json[pos] != '"') return false;
    ++pos;
    std::string val;
    while (pos < json.size() && json[pos] != '"') {
        if (json[pos] == '\\' && pos + 1 < json.size()) {
            ++pos;
            switch (json[pos]) {
            case 'n': val.push_back('\n'); break;
            case 'r': val.push_back('\r'); break;
            case 't': val.push_back('\t'); break;
            default:  val.push_back(json[pos]); break;
            }
        } else {
            val.push_back(json[pos]);
        }
        ++pos;
    }
    outVal = std::move(val);
    return true;
}

bool ExtractJsonBool(const std::string& json, const char* key, bool& outVal) {
    const std::string pat = std::string("\"") + key + "\"";
    size_t pos = json.find(pat);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + pat.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) ++pos;
    if (json.compare(pos, 4, "true") == 0) { outVal = true; return true; }
    if (json.compare(pos, 5, "false") == 0) { outVal = false; return true; }
    return false;
}

bool ExtractJsonUint32(const std::string& json, const char* key, uint32_t& outVal) {
    const std::string pat = std::string("\"") + key + "\"";
    size_t pos = json.find(pat);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + pat.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) ++pos;
    char* endp = nullptr;
    unsigned long v = std::strtoul(json.c_str() + pos, &endp, 10);
    if (endp == json.c_str() + pos) return false;
    outVal = static_cast<uint32_t>(v);
    return true;
}

// Pure MS-VHDX direct block reader/writer: zero admin privileges required, <1ms latency,
// supports both Dynamic Expanding and Fixed VHDX files natively.
struct VhdxDirectFile {
    HANDLE hFile = INVALID_HANDLE_VALUE;
    uint64_t batOffset = 0;
    uint32_t batLength = 0;
    uint64_t virtualDiskSize = 0;
    uint32_t blockSize = 0;
    uint32_t logicalSectorSize = 512;
    uint64_t chunkRatio = 0;

    ~VhdxDirectFile() { Close(); }

    void Close() {
        if (hFile != INVALID_HANDLE_VALUE) {
            CloseHandle(hFile);
            hFile = INVALID_HANDLE_VALUE;
        }
    }

    bool ReadExactAt(uint64_t pos, void* dst, size_t len) const {
        LARGE_INTEGER li{};
        li.QuadPart = static_cast<LONGLONG>(pos);
        if (!SetFilePointerEx(hFile, li, nullptr, FILE_BEGIN)) return false;
        uint8_t* p = static_cast<uint8_t*>(dst);
        size_t got = 0;
        while (got < len) {
            const DWORD chunk = static_cast<DWORD>(std::min<size_t>(len - got, 4u * 1024u * 1024u));
            DWORD rd = 0;
            if (!ReadFile(hFile, p + got, chunk, &rd, nullptr) || rd == 0) return false;
            got += rd;
        }
        return true;
    }

    bool WriteExactAt(uint64_t pos, const void* src, size_t len) const {
        LARGE_INTEGER li{};
        li.QuadPart = static_cast<LONGLONG>(pos);
        if (!SetFilePointerEx(hFile, li, nullptr, FILE_BEGIN)) return false;
        const uint8_t* p = static_cast<const uint8_t*>(src);
        size_t done = 0;
        while (done < len) {
            const DWORD chunk = static_cast<DWORD>(std::min<size_t>(len - done, 4u * 1024u * 1024u));
            DWORD wr = 0;
            if (!WriteFile(hFile, p + done, chunk, &wr, nullptr) || wr == 0) return false;
            done += wr;
        }
        return true;
    }

    bool Open(const std::wstring& path, bool readOnly, std::wstring* errorOut) {
        hFile = CreateFileW(
            path.c_str(),
            readOnly ? GENERIC_READ : (GENERIC_READ | GENERIC_WRITE),
            FILE_SHARE_READ | (readOnly ? FILE_SHARE_WRITE : 0),
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (hFile == INVALID_HANDLE_VALUE) {
            if (errorOut) *errorOut = L"CreateFileW(" + path + L") failed err=" + std::to_wstring(GetLastError());
            return false;
        }

        char sig[8]{};
        if (!ReadExactAt(0, sig, 8) || std::memcmp(sig, "vhdxfile", 8) != 0) {
            if (errorOut) *errorOut = L"Not a valid VHDX file: " + path;
            Close();
            return false;
        }

        // Parse Region Table 1 (0x30000)
        VhdxRegionHeader regHdr{};
        if (!ReadExactAt(0x30000, &regHdr, sizeof(regHdr)) || std::memcmp(regHdr.signature, "regi", 4) != 0 || regHdr.entryCount > 2048) {
            if (errorOut) *errorOut = L"Invalid VHDX region table";
            Close();
            return false;
        }

        uint64_t metaOffset = 0;
        uint32_t metaLength = 0;
        std::vector<VhdxRegionEntry> regEntries(regHdr.entryCount);
        if (!ReadExactAt(0x30000 + sizeof(regHdr), regEntries.data(), regEntries.size() * sizeof(VhdxRegionEntry))) {
            if (errorOut) *errorOut = L"Failed reading VHDX region entries";
            Close();
            return false;
        }
        for (const auto& e : regEntries) {
            if (IsEqualGUID(e.guid, kVhdxGuidBat)) {
                batOffset = e.fileOffset;
                batLength = e.length;
            } else if (IsEqualGUID(e.guid, kVhdxGuidMetadata)) {
                metaOffset = e.fileOffset;
                metaLength = e.length;
            }
        }
        if (batOffset == 0 || metaOffset == 0 || metaLength < sizeof(VhdxMetadataHeader)) {
            if (errorOut) *errorOut = L"Missing BAT or Metadata region in VHDX";
            Close();
            return false;
        }

        VhdxMetadataHeader metaHdr{};
        if (!ReadExactAt(metaOffset, &metaHdr, sizeof(metaHdr)) || std::memcmp(metaHdr.signature, "metadata", 8) != 0 || metaHdr.entryCount > 2048) {
            if (errorOut) *errorOut = L"Invalid VHDX metadata header";
            Close();
            return false;
        }

        std::vector<VhdxMetadataEntry> metaEntries(metaHdr.entryCount);
        if (!ReadExactAt(metaOffset + sizeof(metaHdr), metaEntries.data(), metaEntries.size() * sizeof(VhdxMetadataEntry))) {
            if (errorOut) *errorOut = L"Failed reading VHDX metadata entries";
            Close();
            return false;
        }

        for (const auto& m : metaEntries) {
            if (IsEqualGUID(m.itemId, kVhdxMetaFileParams) && m.length >= 8) {
                uint32_t fp[2]{};
                if (!ReadExactAt(metaOffset + m.offset, fp, sizeof(fp))) { Close(); return false; }
                blockSize = fp[0];
                if ((fp[1] & 2u) != 0) {
                    if (errorOut) *errorOut = L"Differencing VHDX (HasParent) not supported";
                    Close();
                    return false;
                }
            } else if (IsEqualGUID(m.itemId, kVhdxMetaVirtualSize) && m.length >= 8) {
                if (!ReadExactAt(metaOffset + m.offset, &virtualDiskSize, 8)) { Close(); return false; }
            } else if (IsEqualGUID(m.itemId, kVhdxMetaLogicalSectorSize) && m.length >= 4) {
                if (!ReadExactAt(metaOffset + m.offset, &logicalSectorSize, 4)) { Close(); return false; }
            }
        }

        if (blockSize < (1u << 20) || (blockSize & (blockSize - 1u)) != 0 || virtualDiskSize == 0 || logicalSectorSize == 0) {
            if (errorOut) *errorOut = L"Invalid VHDX geometry parameters";
            Close();
            return false;
        }
        chunkRatio = ((1ull << 23) * static_cast<uint64_t>(logicalSectorSize)) / static_cast<uint64_t>(blockSize);
        if (chunkRatio == 0) {
            if (errorOut) *errorOut = L"Invalid VHDX chunk ratio";
            Close();
            return false;
        }
        return true;
    }

    bool GetBatEntryOffset(uint64_t payloadBlockIndex, uint64_t& outBatFilePos) const {
        const uint64_t batIndex = payloadBlockIndex + (payloadBlockIndex / chunkRatio);
        const uint64_t byteOff = batIndex * 8ull;
        if (byteOff + 8ull > batLength) return false;
        outBatFilePos = batOffset + byteOff;
        return true;
    }
};

bool ParseBootBuffer(const std::vector<uint8_t>& buf, BootImageInfo& outInfo, std::vector<uint8_t>* outKernel) {
    outInfo = BootImageInfo{};
    if (buf.size() < kBootV3PageSize) {
        outInfo.errorDetail = L"Boot image smaller than 4096 bytes";
        return false;
    }

    BootImgHeaderV3 hdr{};
    std::memcpy(&hdr, buf.data(), sizeof(hdr));
    if (std::memcmp(hdr.magic, "ANDROID!", 8) != 0) {
        outInfo.errorDetail = L"Invalid boot image magic (expected ANDROID!)";
        return false;
    }
    if (hdr.headerVersion != 3u && hdr.headerVersion != 4u) {
        outInfo.errorDetail = L"Unsupported boot image header version: " + std::to_wstring(hdr.headerVersion);
        return false;
    }
    if (hdr.kernelSize == 0 || hdr.kernelSize > kMaxKernelBytes) {
        outInfo.errorDetail = L"Invalid kernel_size: " + std::to_wstring(hdr.kernelSize);
        return false;
    }
    if (hdr.ramdiskSize > kMaxRamdiskBytes) {
        outInfo.errorDetail = L"Invalid ramdisk_size: " + std::to_wstring(hdr.ramdiskSize);
        return false;
    }

    const uint32_t kAligned = AlignUp32(hdr.kernelSize, kBootV3PageSize);
    const uint32_t rAligned = AlignUp32(hdr.ramdiskSize, kBootV3PageSize);
    const size_t totalNeeded = static_cast<size_t>(kBootV3PageSize) + kAligned + rAligned;
    if (buf.size() < totalNeeded) {
        outInfo.errorDetail = L"Boot image truncated (have " + std::to_wstring(buf.size()) +
                              L", need " + std::to_wstring(totalNeeded) + L")";
        return false;
    }

    outInfo.valid = true;
    outInfo.headerVersion = hdr.headerVersion;
    outInfo.kernelSize = hdr.kernelSize;
    outInfo.ramdiskSize = hdr.ramdiskSize;
    outInfo.osVersion = hdr.osVersion;

    size_t cmdLen = 0;
    while (cmdLen < sizeof(hdr.cmdline) && hdr.cmdline[cmdLen] != '\0') ++cmdLen;
    outInfo.cmdline.assign(hdr.cmdline, cmdLen);

    outInfo.payloadSha256 = ComputeSha256Hex(buf.data(), totalNeeded);
    outInfo.kernelSha256 = ComputeSha256Hex(buf.data() + kBootV3PageSize, hdr.kernelSize);

    if (outKernel) {
        outKernel->assign(buf.data() + kBootV3PageSize, buf.data() + kBootV3PageSize + hdr.kernelSize);
    }
    return true;
}

std::string ReadCString(const uint8_t* data, size_t maxLen) {
    size_t n = 0;
    while (n < maxLen && data[n] != '\0') ++n;
    return std::string(reinterpret_cast<const char*>(data), n);
}

} // namespace

std::wstring ComputeSha256Hex(const uint8_t* data, size_t size) {
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) {
        return {};
    }
    DWORD objLen = 0, cbData = 0;
    BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&objLen), sizeof(objLen), &cbData, 0);
    std::vector<uint8_t> hashObj(objLen);
    std::array<uint8_t, 32> digest{};

    BCRYPT_HASH_HANDLE hHash = nullptr;
    std::wstring hex;
    if (BCryptCreateHash(hAlg, &hHash, hashObj.data(), objLen, nullptr, 0, 0) == 0) {
        if (size == 0 || BCryptHashData(hHash, const_cast<PUCHAR>(data), static_cast<ULONG>(size), 0) == 0) {
            if (BCryptFinishHash(hHash, digest.data(), static_cast<ULONG>(digest.size()), 0) == 0) {
                static constexpr wchar_t kHex[] = L"0123456789ABCDEF";
                hex.reserve(64);
                for (uint8_t b : digest) {
                    hex.push_back(kHex[b >> 4]);
                    hex.push_back(kHex[b & 0x0F]);
                }
            }
        }
        BCryptDestroyHash(hHash);
    }
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return hex;
}

std::wstring ComputeFileSha256Hex(const std::wstring& filePath) {
    HANDLE hFile = CreateFileW(filePath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return {};

    BCRYPT_ALG_HANDLE hAlg = nullptr;
    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) {
        CloseHandle(hFile);
        return {};
    }
    DWORD objLen = 0, cbData = 0;
    BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&objLen), sizeof(objLen), &cbData, 0);
    std::vector<uint8_t> hashObj(objLen);
    std::array<uint8_t, 32> digest{};
    std::vector<uint8_t> chunk(1024 * 1024);

    BCRYPT_HASH_HANDLE hHash = nullptr;
    std::wstring hex;
    if (BCryptCreateHash(hAlg, &hHash, hashObj.data(), objLen, nullptr, 0, 0) == 0) {
        bool ok = true;
        for (;;) {
            DWORD got = 0;
            if (!ReadFile(hFile, chunk.data(), static_cast<DWORD>(chunk.size()), &got, nullptr)) {
                ok = false;
                break;
            }
            if (got == 0) break;
            if (BCryptHashData(hHash, chunk.data(), got, 0) != 0) {
                ok = false;
                break;
            }
        }
        if (ok && BCryptFinishHash(hHash, digest.data(), static_cast<ULONG>(digest.size()), 0) == 0) {
            static constexpr wchar_t kHex[] = L"0123456789ABCDEF";
            hex.reserve(64);
            for (uint8_t b : digest) {
                hex.push_back(kHex[b >> 4]);
                hex.push_back(kHex[b & 0x0F]);
            }
        }
        BCryptDestroyHash(hHash);
    }
    BCryptCloseAlgorithmProvider(hAlg, 0);
    CloseHandle(hFile);
    return hex;
}

bool LoadBootloaderState(BootloaderState& outState, const std::wstring& path) {
    outState = BootloaderState{};
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
        return false;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string json = ss.str();

    ExtractJsonBool(json, "locked", outState.locked);
    ExtractJsonBool(json, "oem_unlock_allowed", outState.oemUnlockAllowed);
    ExtractJsonBool(json, "has_magisk_ramdisk", outState.hasMagiskRamdisk);
    ExtractJsonUint32(json, "consecutive_failures", outState.consecutiveFailures);
    ExtractJsonUint32(json, "boot_header_version", outState.bootHeaderVersion);
    ExtractJsonUint32(json, "boot_kernel_size", outState.bootKernelSize);
    ExtractJsonUint32(json, "boot_ramdisk_size", outState.bootRamdiskSize);

    std::string s;
    if (ExtractJsonString(json, "stock_boot_sha256", s)) outState.stockBootSha256 = Utf8ToWide(s);
    if (ExtractJsonString(json, "active_boot_sha256", s)) outState.activeBootSha256 = Utf8ToWide(s);
    if (ExtractJsonString(json, "active_kernel_sha256", s)) outState.activeKernelSha256 = Utf8ToWide(s);
    if (ExtractJsonString(json, "active_kernel_path", s)) outState.activeKernelPath = Utf8ToWide(s);
    if (ExtractJsonString(json, "stock_boot_backup", s)) outState.stockBootBackupPath = Utf8ToWide(s);
    if (ExtractJsonString(json, "last_good_boot_backup", s)) outState.lastGoodBootBackupPath = Utf8ToWide(s);
    if (ExtractJsonString(json, "next_boot_mode", s)) outState.nextBootMode = Utf8ToWide(s);
    if (ExtractJsonString(json, "last_boot_error", s)) outState.lastBootError = Utf8ToWide(s);
    return true;
}

bool SaveBootloaderState(const BootloaderState& state, const std::wstring& path) {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);

    std::ostringstream ss;
    ss << "{\n"
       << "  \"locked\": " << (state.locked ? "true" : "false") << ",\n"
       << "  \"oem_unlock_allowed\": " << (state.oemUnlockAllowed ? "true" : "false") << ",\n"
       << "  \"stock_boot_sha256\": \"" << JsonEscape(WideToUtf8(state.stockBootSha256)) << "\",\n"
       << "  \"active_boot_sha256\": \"" << JsonEscape(WideToUtf8(state.activeBootSha256)) << "\",\n"
       << "  \"active_kernel_sha256\": \"" << JsonEscape(WideToUtf8(state.activeKernelSha256)) << "\",\n"
       << "  \"active_kernel_path\": \"" << JsonEscape(WideToUtf8(state.activeKernelPath)) << "\",\n"
       << "  \"stock_boot_backup\": \"" << JsonEscape(WideToUtf8(state.stockBootBackupPath)) << "\",\n"
       << "  \"last_good_boot_backup\": \"" << JsonEscape(WideToUtf8(state.lastGoodBootBackupPath)) << "\",\n"
       << "  \"next_boot_mode\": \"" << JsonEscape(WideToUtf8(state.nextBootMode)) << "\",\n"
       << "  \"last_boot_error\": \"" << JsonEscape(WideToUtf8(state.lastBootError)) << "\",\n"
       << "  \"consecutive_failures\": " << state.consecutiveFailures << ",\n"
       << "  \"has_magisk_ramdisk\": " << (state.hasMagiskRamdisk ? "true" : "false") << ",\n"
       << "  \"boot_header_version\": " << state.bootHeaderVersion << ",\n"
       << "  \"boot_kernel_size\": " << state.bootKernelSize << ",\n"
       << "  \"boot_ramdisk_size\": " << state.bootRamdiskSize << "\n"
       << "}\n";

    const std::wstring tmpPath = path + L".tmp";
    {
        std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) return false;
        const std::string body = ss.str();
        out.write(body.data(), static_cast<std::streamsize>(body.size()));
        if (!out.good()) return false;
    }
    if (!MoveFileExW(tmpPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        return false;
    }
    // Ensure interactive users (OpenWsaRecovery) can also read/update bootloader_state.json even when created by LocalSystem
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FA;;;AU)", SDDL_REVISION_1, &sd, nullptr) && sd) {
        SetFileSecurityW(path.c_str(), DACL_SECURITY_INFORMATION, sd);
        LocalFree(sd);
    }
    return true;
}

bool ReadVhdxBytes(const std::wstring& vhdxPath, uint64_t offset, size_t length, std::vector<uint8_t>& outBytes, std::wstring* errorOut) {
    outBytes.clear();
    if (length == 0) return true;

    VhdxDirectFile vhd;
    if (!vhd.Open(vhdxPath, true, errorOut)) {
        return false;
    }
    if (offset + length > vhd.virtualDiskSize) {
        if (errorOut) *errorOut = L"ReadVhdxBytes out of virtual disk bounds";
        return false;
    }

    outBytes.assign(length, 0);
    size_t done = 0;
    while (done < length) {
        const uint64_t cur = offset + done;
        const uint64_t pb = cur / vhd.blockSize;
        const uint64_t inBlk = cur % vhd.blockSize;
        const size_t step = static_cast<size_t>(std::min<uint64_t>(length - done, vhd.blockSize - inBlk));

        uint64_t batPos = 0;
        if (!vhd.GetBatEntryOffset(pb, batPos)) {
            if (errorOut) *errorOut = L"BAT index out of range";
            return false;
        }
        uint64_t entry = 0;
        if (!vhd.ReadExactAt(batPos, &entry, 8)) {
            if (errorOut) *errorOut = L"Failed reading BAT entry";
            return false;
        }
        const uint64_t state = entry & 0x7ull;
        if (state == 6ull) { // PAYLOAD_BLOCK_FULLY_PRESENT
            const uint64_t physOff = (entry & ~0xFFFFFull) + inBlk;
            if (!vhd.ReadExactAt(physOff, outBytes.data() + done, step)) {
                if (errorOut) *errorOut = L"Failed reading payload block";
                return false;
            }
        }
        // Any non-present / zero state leaves outBytes zero-filled.
        done += step;
    }
    return true;
}

bool WriteVhdxBytes(const std::wstring& vhdxPath, uint64_t offset, const uint8_t* data, size_t length, std::wstring* errorOut) {
    if (length == 0) return true;

    VhdxDirectFile vhd;
    if (!vhd.Open(vhdxPath, false, errorOut)) {
        return false;
    }
    if (offset + length > vhd.virtualDiskSize) {
        if (errorOut) *errorOut = L"WriteVhdxBytes out of virtual disk bounds";
        return false;
    }

    size_t done = 0;
    while (done < length) {
        const uint64_t cur = offset + done;
        const uint64_t pb = cur / vhd.blockSize;
        const uint64_t inBlk = cur % vhd.blockSize;
        const size_t step = static_cast<size_t>(std::min<uint64_t>(length - done, vhd.blockSize - inBlk));

        uint64_t batPos = 0;
        if (!vhd.GetBatEntryOffset(pb, batPos)) {
            if (errorOut) *errorOut = L"BAT index out of range";
            return false;
        }
        uint64_t entry = 0;
        if (!vhd.ReadExactAt(batPos, &entry, 8)) {
            if (errorOut) *errorOut = L"Failed reading BAT entry";
            return false;
        }
        uint64_t state = entry & 0x7ull;
        uint64_t blockFileOff = entry & ~0xFFFFFull;

        if (state != 6ull) {
            // Allocate a new 1 MiB-aligned block at EOF for dynamic expanding VHDX
            LARGE_INTEGER fileSize{};
            if (!GetFileSizeEx(vhd.hFile, &fileSize)) {
                if (errorOut) *errorOut = L"GetFileSizeEx failed";
                return false;
            }
            blockFileOff = AlignUp64(static_cast<uint64_t>(fileSize.QuadPart), 1024ull * 1024ull);
            std::vector<uint8_t> zeros(vhd.blockSize, 0);
            if (!vhd.WriteExactAt(blockFileOff, zeros.data(), zeros.size())) {
                if (errorOut) *errorOut = L"Failed allocating dynamic VHDX block";
                return false;
            }
            const uint64_t newEntry = (blockFileOff & ~0xFFFFFull) | 6ull;
            if (!vhd.WriteExactAt(batPos, &newEntry, 8)) {
                if (errorOut) *errorOut = L"Failed updating BAT entry";
                return false;
            }
        }

        if (!vhd.WriteExactAt(blockFileOff + inBlk, data + done, step)) {
            if (errorOut) *errorOut = L"Failed writing payload block";
            return false;
        }
        done += step;
    }

    FlushFileBuffers(vhd.hFile);
    return true;
}

bool InspectBootImageFile(const std::wstring& rawImgPath, BootImageInfo& outInfo, std::vector<uint8_t>* outKernel) {
    std::ifstream f(rawImgPath, std::ios::binary | std::ios::ate);
    if (!f.is_open()) {
        outInfo = BootImageInfo{};
        outInfo.errorDetail = L"Cannot open boot image: " + rawImgPath;
        return false;
    }
    const auto sz = f.tellg();
    if (sz < static_cast<std::streamoff>(kBootV3PageSize) || sz > static_cast<std::streamoff>(128 * 1024 * 1024)) {
        outInfo = BootImageInfo{};
        outInfo.errorDetail = L"Unexpected boot image size";
        return false;
    }
    f.seekg(0, std::ios::beg);
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    if (!f.read(reinterpret_cast<char*>(buf.data()), sz)) {
        outInfo = BootImageInfo{};
        outInfo.errorDetail = L"Read error on boot image";
        return false;
    }
    return ParseBootBuffer(buf, outInfo, outKernel);
}

bool InspectBootVhdx(const std::wstring& bootVhdxPath, BootImageInfo& outInfo, std::vector<uint8_t>* outKernel) {
    outInfo = BootImageInfo{};
    std::vector<uint8_t> hdrPage;
    std::wstring err;
    if (!ReadVhdxBytes(bootVhdxPath, 0, kBootV3PageSize, hdrPage, &err)) {
        outInfo.errorDetail = err;
        return false;
    }

    BootImgHeaderV3 hdr{};
    std::memcpy(&hdr, hdrPage.data(), sizeof(hdr));
    if (std::memcmp(hdr.magic, "ANDROID!", 8) != 0) {
        outInfo.errorDetail = L"boot.vhdx does not start with ANDROID! magic";
        return false;
    }
    if ((hdr.headerVersion != 3u && hdr.headerVersion != 4u) ||
        hdr.kernelSize == 0 || hdr.kernelSize > kMaxKernelBytes || hdr.ramdiskSize > kMaxRamdiskBytes) {
        outInfo.errorDetail = L"boot.vhdx has invalid header fields";
        return false;
    }

    const size_t totalBytes = static_cast<size_t>(kBootV3PageSize) +
                              AlignUp32(hdr.kernelSize, kBootV3PageSize) +
                              AlignUp32(hdr.ramdiskSize, kBootV3PageSize);
    std::vector<uint8_t> fullPayload;
    if (!ReadVhdxBytes(bootVhdxPath, 0, totalBytes, fullPayload, &err)) {
        outInfo.errorDetail = err;
        return false;
    }
    return ParseBootBuffer(fullPayload, outInfo, outKernel);
}

bool FlashBootImageToVhdx(const std::wstring& rawImgPath, const std::wstring& bootVhdxPath, BootImageInfo* outInfo, std::wstring* errorOut) {
    std::ifstream f(rawImgPath, std::ios::binary | std::ios::ate);
    if (!f.is_open()) {
        if (errorOut) *errorOut = L"Cannot open source boot.img: " + rawImgPath;
        return false;
    }
    const auto sz = f.tellg();
    if (sz < static_cast<std::streamoff>(kBootV3PageSize) || sz > static_cast<std::streamoff>(64 * 1024 * 1024)) {
        if (errorOut) *errorOut = L"Source boot.img size out of range (must be 4 KiB..64 MiB)";
        return false;
    }
    f.seekg(0, std::ios::beg);
    std::vector<uint8_t> raw(static_cast<size_t>(sz));
    if (!f.read(reinterpret_cast<char*>(raw.data()), sz)) {
        if (errorOut) *errorOut = L"Failed reading source boot.img";
        return false;
    }

    BootImageInfo info;
    if (!ParseBootBuffer(raw, info, nullptr)) {
        if (errorOut) *errorOut = info.errorDetail;
        return false;
    }

    const size_t payloadLen = static_cast<size_t>(kBootV3PageSize) +
                              AlignUp32(info.kernelSize, kBootV3PageSize) +
                              AlignUp32(info.ramdiskSize, kBootV3PageSize);
    if (!WriteVhdxBytes(bootVhdxPath, 0, raw.data(), payloadLen, errorOut)) {
        return false;
    }
    if (outInfo) {
        *outInfo = std::move(info);
    }
    return true;
}

bool ReadMiscBcbFromVhdx(const std::wstring& miscVhdxPath, MiscBcb& outBcb, std::wstring* errorOut) {
    outBcb = MiscBcb{};
    std::vector<uint8_t> page;
    if (!ReadVhdxBytes(miscVhdxPath, 0, 4096u, page, errorOut)) {
        return false;
    }
    if (page.size() < 2048u) return false;
    outBcb.command = ReadCString(page.data() + 0, 32);
    outBcb.status = ReadCString(page.data() + 32, 32);
    outBcb.recovery = ReadCString(page.data() + 64, 768);
    return true;
}

bool WriteMiscBcbToVhdx(const std::wstring& miscVhdxPath, const MiscBcb& bcb, std::wstring* errorOut) {
    std::vector<uint8_t> page(4096u, 0);
    const size_t cmdLen = std::min<size_t>(bcb.command.size(), 31);
    const size_t stLen = std::min<size_t>(bcb.status.size(), 31);
    const size_t recLen = std::min<size_t>(bcb.recovery.size(), 767);
    if (cmdLen > 0) std::memcpy(page.data() + 0, bcb.command.data(), cmdLen);
    if (stLen > 0) std::memcpy(page.data() + 32, bcb.status.data(), stLen);
    if (recLen > 0) std::memcpy(page.data() + 64, bcb.recovery.data(), recLen);
    return WriteVhdxBytes(miscVhdxPath, 0, page.data(), page.size(), errorOut);
}

bool ClearMiscBcbInVhdx(const std::wstring& miscVhdxPath, std::wstring* errorOut) {
    MiscBcb empty{};
    return WriteMiscBcbToVhdx(miscVhdxPath, empty, errorOut);
}

namespace {

bool LaunchInteractiveViaTaskScheduler(
    DWORD activeSession,
    const std::wstring& exePath,
    const std::wstring& args,
    const std::wstring& workDir,
    std::wstring* errorOut) noexcept {
    LPWSTR userBuf = nullptr;
    DWORD userBytes = 0;
    LPWSTR domBuf = nullptr;
    DWORD domBytes = 0;
    if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, activeSession, WTSUserName, &userBuf, &userBytes) ||
        !userBuf || !*userBuf) {
        if (userBuf) WTSFreeMemory(userBuf);
        if (errorOut) *errorOut = L"WTSQuerySessionInformation(WTSUserName) failed err=" + std::to_wstring(GetLastError());
        return false;
    }
    WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, activeSession, WTSDomainName, &domBuf, &domBytes);
    std::wstring qualifiedUser;
    if (domBuf && *domBuf) {
        qualifiedUser = std::wstring(domBuf) + L"\\" + std::wstring(userBuf);
    } else {
        qualifiedUser = std::wstring(userBuf);
    }
    WTSFreeMemory(userBuf);
    if (domBuf) WTSFreeMemory(domBuf);

    const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool didInit = (hrCom == S_OK || hrCom == S_FALSE);

    bool ok = false;
    ITaskService* pService = nullptr;
    ITaskFolder* pRootFolder = nullptr;
    ITaskDefinition* pTask = nullptr;
    IPrincipal* pPrincipal = nullptr;
    ITaskSettings* pSettings = nullptr;
    IActionCollection* pActions = nullptr;
    IAction* pAction = nullptr;
    IExecAction* pExecAction = nullptr;
    IRegisteredTask* pRegisteredTask = nullptr;
    IRunningTask* pRunningTask = nullptr;

    auto failHr = [&](const wchar_t* step, HRESULT hr) {
        if (errorOut) {
            wchar_t buf[160]{};
            std::swprintf(buf, 160, L"TaskScheduler %ls hr=0x%08lX (user=%ls)",
                step, static_cast<unsigned long>(hr), qualifiedUser.c_str());
            *errorOut = buf;
        }
    };

    HRESULT hr = CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&pService));
    if (FAILED(hr) || !pService) {
        failHr(L"CoCreateInstance", hr);
        goto cleanup;
    }
    hr = pService->Connect(_variant_t(), _variant_t(), _variant_t(), _variant_t());
    if (FAILED(hr)) {
        failHr(L"Connect", hr);
        goto cleanup;
    }
    hr = pService->GetFolder(_bstr_t(L"\\"), &pRootFolder);
    if (FAILED(hr) || !pRootFolder) {
        failHr(L"GetFolder", hr);
        goto cleanup;
    }
    hr = pService->NewTask(0, &pTask);
    if (FAILED(hr) || !pTask) {
        failHr(L"NewTask", hr);
        goto cleanup;
    }
    hr = pTask->get_Principal(&pPrincipal);
    if (SUCCEEDED(hr) && pPrincipal) {
        pPrincipal->put_UserId(_bstr_t(qualifiedUser.c_str()));
        pPrincipal->put_LogonType(TASK_LOGON_INTERACTIVE_TOKEN);
        pPrincipal->put_RunLevel(TASK_RUNLEVEL_LUA);
    }
    hr = pTask->get_Settings(&pSettings);
    if (SUCCEEDED(hr) && pSettings) {
        pSettings->put_DisallowStartIfOnBatteries(VARIANT_FALSE);
        pSettings->put_StopIfGoingOnBatteries(VARIANT_FALSE);
        pSettings->put_AllowDemandStart(VARIANT_TRUE);
        pSettings->put_StartWhenAvailable(VARIANT_FALSE);
        pSettings->put_MultipleInstances(TASK_INSTANCES_PARALLEL);
        pSettings->put_ExecutionTimeLimit(_bstr_t(L"PT0S"));
    }
    hr = pTask->get_Actions(&pActions);
    if (FAILED(hr) || !pActions) {
        failHr(L"get_Actions", hr);
        goto cleanup;
    }
    hr = pActions->Create(TASK_ACTION_EXEC, &pAction);
    if (FAILED(hr) || !pAction) {
        failHr(L"Actions::Create", hr);
        goto cleanup;
    }
    hr = pAction->QueryInterface(IID_PPV_ARGS(&pExecAction));
    if (FAILED(hr) || !pExecAction) {
        failHr(L"QI(IExecAction)", hr);
        goto cleanup;
    }
    pExecAction->put_Path(_bstr_t(exePath.c_str()));
    pExecAction->put_Arguments(_bstr_t(args.c_str()));
    pExecAction->put_WorkingDirectory(_bstr_t(workDir.c_str()));

    hr = pRootFolder->RegisterTaskDefinition(
        _bstr_t(L"OpenWsaRecoveryLaunch"),
        pTask,
        TASK_CREATE_OR_UPDATE,
        _variant_t(qualifiedUser.c_str()),
        _variant_t(),
        TASK_LOGON_INTERACTIVE_TOKEN,
        _variant_t(L""),
        &pRegisteredTask);
    if (FAILED(hr) || !pRegisteredTask) {
        failHr(L"RegisterTaskDefinition", hr);
        goto cleanup;
    }
    hr = pRegisteredTask->Run(_variant_t(), &pRunningTask);
    if (FAILED(hr)) {
        failHr(L"Run", hr);
        goto cleanup;
    }
    ok = true;

cleanup:
    if (pRunningTask) pRunningTask->Release();
    if (pRegisteredTask) pRegisteredTask->Release();
    if (pExecAction) pExecAction->Release();
    if (pAction) pAction->Release();
    if (pActions) pActions->Release();
    if (pSettings) pSettings->Release();
    if (pPrincipal) pPrincipal->Release();
    if (pTask) pTask->Release();
    if (pRootFolder) pRootFolder->Release();
    if (pService) pService->Release();
    if (didInit) CoUninitialize();
    return ok;
}

} // namespace

bool LaunchRecoveryUi(const std::wstring& installPath, const std::wstring& mode, std::wstring* errorOut) {
    std::error_code ec;
    std::filesystem::path exe = std::filesystem::path(installPath) / L"OpenWsaRecovery.exe";
    if (!std::filesystem::exists(exe, ec)) {
        exe = std::filesystem::path(installPath) / L"WsaClient" / L"OpenWsaRecovery.exe";
    }
    if (!std::filesystem::exists(exe, ec)) {
        exe = L"D:\\WSABuilds\\WSA\\OpenWsaRecovery.exe";
    }
    if (!std::filesystem::exists(exe, ec)) {
        if (errorOut) *errorOut = L"OpenWsaRecovery.exe not found";
        return false;
    }

    const std::wstring args = L"--mode " + mode;
    std::wstring cmdLine = L"\"" + exe.wstring() + L"\" " + args;

    // Detect if running in Session 0 (Windows Service) vs interactive user session
    DWORD mySessionId = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &mySessionId);

    if (mySessionId == 0) {
        const DWORD activeSession = WTSGetActiveConsoleSessionId();
        if (activeSession == 0xFFFFFFFFu) {
            if (errorOut) *errorOut = L"No active console session";
            return false;
        }
        // NOTE: WsaService.exe is an MSIX-packaged LocalSystem desktop6:Service.
        // Calling CreateProcessAsUserW directly from a packaged Session-0 service triggers a
        // Windows 11 KERNELBASE AppX token inheritance AV (0xC0000005). Delegating launch to
        // Windows Task Scheduler (svchost, TASK_LOGON_INTERACTIVE_TOKEN) launches cleanly into
        // the active user's desktop session with zero AppX crash!
        return LaunchInteractiveViaTaskScheduler(
            activeSession,
            exe.wstring(),
            args,
            exe.parent_path().wstring(),
            errorOut);
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmdBuf(cmdLine.begin(), cmdLine.end());
    cmdBuf.push_back(L'\0');
    const BOOL ok = CreateProcessW(
        exe.c_str(),
        cmdBuf.data(),
        nullptr,
        nullptr,
        FALSE,
        0,
        nullptr,
        exe.parent_path().c_str(),
        &si,
        &pi);
    if (!ok) {
        if (errorOut) *errorOut = L"CreateProcessW failed err=" + std::to_wstring(GetLastError());
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

bool PerformFactoryReset(const std::wstring& userdataVhdxPath, const std::wstring& metadataVhdxPath, std::wstring* errorOut) {
    auto resolveTemplate = [](const wchar_t* primaryName, const wchar_t* fallbackName) -> std::filesystem::path {
        std::error_code ec;
        const std::filesystem::path primary = std::filesystem::path(kTemplatesDir) / primaryName;
        if (std::filesystem::exists(primary, ec)) {
            return primary;
        }
        const std::filesystem::path installRoot = openwsa::common::ResolveInstallRootFromModule();
        if (!installRoot.empty()) {
            const std::filesystem::path rootTpl = installRoot / fallbackName;
            if (std::filesystem::exists(rootTpl, ec)) {
                return rootTpl;
            }
        }
        const std::filesystem::path fallback = std::filesystem::path(L"D:\\WSABuilds\\WSA") / fallbackName;
        if (std::filesystem::exists(fallback, ec)) {
            return fallback;
        }
        return {};
    };

    const std::filesystem::path tplUser = resolveTemplate(L"userdata.empty.vhdx", L"userdata.vhdx");
    const std::filesystem::path tplMeta = resolveTemplate(L"metadata.empty.vhdx", L"metadata.vhdx");

    if (tplUser.empty() || tplMeta.empty()) {
        if (errorOut) *errorOut = L"Factory reset empty VHDX templates missing under " + std::wstring(kTemplatesDir);
        return false;
    }

    auto grantFullAccess = [](const std::wstring& path) {
        PSECURITY_DESCRIPTOR sd = nullptr;
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FA;;;AU)", SDDL_REVISION_1, &sd, nullptr) && sd) {
            SetFileSecurityW(path.c_str(), DACL_SECURITY_INFORMATION, sd);
            LocalFree(sd);
        }
    };

    auto replaceFile = [&](const std::filesystem::path& src, const std::wstring& dst) -> bool {
        if (dst.empty()) return true;
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(dst).parent_path(), ec);
        const std::wstring tmp = dst + L".wipe_tmp";
        if (!CopyFileW(src.c_str(), tmp.c_str(), FALSE)) {
            if (errorOut) *errorOut = L"CopyFileW failed err=" + std::to_wstring(GetLastError());
            return false;
        }
        // Retry briefly in case Hyper-V is still releasing VHDX file handles right after VM exit.
        DWORD lastErr = 0;
        bool moved = false;
        for (int attempt = 0; attempt < 15; ++attempt) {
            if (MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                moved = true;
                break;
            }
            lastErr = GetLastError();
            if (lastErr != ERROR_SHARING_VIOLATION && lastErr != ERROR_ACCESS_DENIED && lastErr != ERROR_LOCK_VIOLATION) {
                break;
            }
            Sleep(300);
        }
        if (!moved) {
            DeleteFileW(tmp.c_str());
            if (errorOut) *errorOut = L"MoveFileExW failed err=" + std::to_wstring(lastErr);
            return false;
        }
        grantFullAccess(dst);
        return true;
    };

    auto removeSiblingIfLegacyV2 = [](const std::wstring& dstPath, const wchar_t* legacyName) {
        if (dstPath.empty()) return;
        const std::filesystem::path dst(dstPath);
        const std::filesystem::path legacy = dst.parent_path() / legacyName;
        std::error_code ec;
        if (_wcsicmp(dst.filename().c_str(), legacyName) != 0 && std::filesystem::exists(legacy, ec)) {
            for (int attempt = 0; attempt < 10; ++attempt) {
                if (DeleteFileW(legacy.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND) {
                    break;
                }
                Sleep(200);
            }
        }
    };

    if (!replaceFile(tplUser, userdataVhdxPath)) return false;
    if (!replaceFile(tplMeta, metadataVhdxPath)) return false;
    removeSiblingIfLegacyV2(userdataVhdxPath, L"userdata.2.vhdx");
    removeSiblingIfLegacyV2(metadataVhdxPath, L"metadata.2.vhdx");
    return true;
}

} // namespace openwsa::boot
