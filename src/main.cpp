// xHCI Interrupt Moderation (IMOD) Disabler
//
// Standalone console utility that disables xHCI IMOD on all detected USB xHCI
// controllers and persists the setting across reboots via Task Scheduler.
//
// Brand name is configured at build time via src/brand.h (BRAND_NAME env var).

#include "imod_common.h"
#include "../Resources/resource.h"

#include <SetupAPI.h>
#include <ShlObj.h>
#include <cfgmgr32.h>
#include <conio.h>
#include <powrprof.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "cfgmgr32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "powrprof.lib")

namespace
{
    // String and path utilities

    std::string ToUtf8(const std::wstring& value)
    {
        if (value.empty())
            return "";

        const int wideLength = static_cast<int>(value.size());
        const int length = WideCharToMultiByte(CP_UTF8, 0, value.c_str(), wideLength, nullptr, 0, nullptr, nullptr);

        if (length <= 0)
            return "";

        std::string result(static_cast<size_t>(length), '\0');
        WideCharToMultiByte(CP_UTF8, 0, value.c_str(), wideLength, result.data(), length, nullptr, nullptr);
        return result;
    }

    std::string HexString(uint64_t value)
    {
        std::ostringstream stream;
        stream << "0x" << std::uppercase << std::hex << value;
        return stream.str();
    }

    std::string SystemErrorString(DWORD error)
    {
        char buffer[512] = {};
        const DWORD length = FormatMessageA(
            FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, error,
            MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), buffer, sizeof(buffer), nullptr);

        std::string message(buffer, length);

        while (!message.empty() && std::strchr("\r\n .", message.back()))
            message.pop_back();

        return "error " + std::to_string(error) + (message.empty() ? "" : ": " + message);
    }

    // Strips whitespace and path-unsafe characters from the brand name for folder names.
    std::wstring BrandSlug()
    {
        std::wstring slug;

        for (wchar_t c : std::wstring(APP_BRAND_NAME_W))
        {
            if (std::iswalnum(c) || c == L'_' || c == L'-')
                slug += c;
        }

        return slug.empty() ? L"IMOD" : slug;
    }

    bool GetExecutablePath(std::filesystem::path& executablePath)
    {
        std::vector<wchar_t> buffer(MAX_PATH);

        while (buffer.size() <= 32768)
        {
            const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));

            if (length == 0)
                return false;

            if (length < buffer.size())
            {
                executablePath = std::wstring(buffer.data(), length);
                return true;
            }

            buffer.resize(buffer.size() * 2);
        }

        return false;
    }

    std::filesystem::path GetInstallDirectory()
    {
        PWSTR programData = nullptr;
        std::filesystem::path base;

        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramData, 0, nullptr, &programData)) && programData)
        {
            base = programData;
            CoTaskMemFree(programData);
        }
        else
        {
            wchar_t expanded[MAX_PATH] = {};
            const DWORD len = ExpandEnvironmentStringsW(L"%ProgramData%", expanded, MAX_PATH);
            base = (len > 0 && len < MAX_PATH) ? std::filesystem::path(expanded) : std::filesystem::path(L"C:\\ProgramData");
        }

        return base / (BrandSlug() + L"IMOD");
    }

    bool IsRunningFromInstallDir()
    {
        std::filesystem::path exePath;

        if (!GetExecutablePath(exePath))
            return false;

        std::error_code ec;
        const std::filesystem::path installDir = GetInstallDirectory();
        return std::filesystem::exists(installDir, ec) &&
            std::filesystem::equivalent(exePath.parent_path(), installDir, ec);
    }

    // Embedded resource extraction

    bool ExtractResourceToFile(UINT resourceId, const std::filesystem::path& destination, std::string& error)
    {
        HMODULE module = GetModuleHandleW(nullptr);
        HRSRC res = FindResourceW(module, MAKEINTRESOURCEW(resourceId), RT_RCDATA);

        if (!res)
        {
            error = "Missing embedded resource " + std::to_string(resourceId) + ".";
            return false;
        }

        const DWORD size = SizeofResource(module, res);
        HGLOBAL loaded = LoadResource(module, res);
        const void* data = loaded ? LockResource(loaded) : nullptr;

        if (!data || size == 0)
        {
            error = "Failed to load embedded resource " + std::to_string(resourceId) + ".";
            return false;
        }

        std::ofstream file(destination, std::ios::out | std::ios::trunc | std::ios::binary);

        if (!file)
        {
            error = "Failed to write " + ToUtf8(destination.wstring()) + ".";
            return false;
        }

        file.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
        file.flush();

        if (!file.good())
        {
            error = "Failed to flush " + ToUtf8(destination.wstring()) + ".";
            return false;
        }

        return true;
    }

    // Transient runtime directory holding extracted driver binaries for the lifetime of a session.
    class DriverRuntime
    {
    public:
        DriverRuntime() = default;
        DriverRuntime(const DriverRuntime&) = delete;
        DriverRuntime& operator=(const DriverRuntime&) = delete;

        ~DriverRuntime()
        {
            Unload();
        }

        bool Load(std::string& error)
        {
            Unload();

            wchar_t tempDir[MAX_PATH + 1] = {};
            const DWORD len = GetTempPathW(MAX_PATH + 1, tempDir);

            if (len == 0 || len > MAX_PATH)
            {
                error = "Could not resolve temporary directory.";
                return false;
            }

            runtimeDir = std::filesystem::path(tempDir) /
                (BrandSlug() + L"IMOD_drv_" + std::to_wstring(GetCurrentProcessId()));

            std::error_code ec;
            std::filesystem::create_directories(runtimeDir, ec);

            if (ec)
            {
                error = "Failed to create temporary driver directory.";
                return false;
            }

            // Extract inpoutx64 (required).
            const std::filesystem::path inpoutSys = runtimeDir / L"inpoutx64.sys";
            const std::filesystem::path inpoutDll = runtimeDir / L"inpoutx64.dll";

            if (!ExtractResourceToFile(IDR_INPOUT_SYS, inpoutSys, error) ||
                !ExtractResourceToFile(IDR_INPOUT_DLL, inpoutDll, error))
            {
                Unload();
                return false;
            }

            inpoutModule = LoadLibraryExW(inpoutDll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);

            if (!inpoutModule)
            {
                error = "Failed to load inpoutx64.dll (" + SystemErrorString(GetLastError()) + ").";
                Unload();
                return false;
            }

            mapPhysToLin = reinterpret_cast<ImodApp::MapPhysToLin_t>(GetProcAddress(inpoutModule, "MapPhysToLin"));
            unmapPhysicalMemory = reinterpret_cast<ImodApp::UnmapPhysicalMemory_t>(GetProcAddress(inpoutModule, "UnmapPhysicalMemory"));
            const auto isDriverOpen = reinterpret_cast<ImodApp::IsInpOutDriverOpen_t>(GetProcAddress(inpoutModule, "IsInpOutDriverOpen"));

            if (!mapPhysToLin || !unmapPhysicalMemory)
            {
                error = "inpoutx64.dll does not export required MMIO functions.";
                Unload();
                return false;
            }

            if (isDriverOpen && !isDriverOpen())
            {
                error = "The inpoutx64.sys driver could not be started (may be blocked by Memory Integrity or Driver Blocklist).";
                Unload();
                return false;
            }

            // Extract and load WinRing0 (optional; falls back to PnP BAR0 if unavailable).
            std::string wrError;
            const std::filesystem::path wrSys = runtimeDir / L"WinRing0x64.sys";
            const std::filesystem::path wrDll = runtimeDir / L"WinRing0x64.dll";

            if (ExtractResourceToFile(IDR_WINRING0_SYS, wrSys, wrError) &&
                ExtractResourceToFile(IDR_WINRING0_DLL, wrDll, wrError))
            {
                winRing0Module = LoadLibraryExW(wrDll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);

                if (winRing0Module)
                {
                    const auto initOls = reinterpret_cast<ImodApp::InitializeOls_t>(GetProcAddress(winRing0Module, "InitializeOls"));
                    deinitializeOls = reinterpret_cast<ImodApp::DeinitializeOls_t>(GetProcAddress(winRing0Module, "DeinitializeOls"));
                    readPciConfigDwordEx = reinterpret_cast<ImodApp::ReadPciConfigDwordEx_t>(GetProcAddress(winRing0Module, "ReadPciConfigDwordEx"));

                    if (initOls && deinitializeOls && readPciConfigDwordEx && initOls())
                    {
                        winRing0Ready = true;
                    }
                    else
                    {
                        FreeLibrary(winRing0Module);
                        winRing0Module = nullptr;
                        deinitializeOls = nullptr;
                        readPciConfigDwordEx = nullptr;
                    }
                }
            }

            return true;
        }

        void Unload()
        {
            if (winRing0Ready && deinitializeOls)
                deinitializeOls();

            winRing0Ready = false;
            deinitializeOls = nullptr;
            readPciConfigDwordEx = nullptr;

            if (winRing0Module)
            {
                FreeLibrary(winRing0Module);
                winRing0Module = nullptr;
            }

            mapPhysToLin = nullptr;
            unmapPhysicalMemory = nullptr;

            if (inpoutModule)
            {
                FreeLibrary(inpoutModule);
                inpoutModule = nullptr;
            }

            if (!runtimeDir.empty())
            {
                std::error_code ec;
                std::filesystem::remove_all(runtimeDir, ec);
                runtimeDir.clear();
            }
        }

        bool IsWinRing0Loaded() const { return winRing0Ready; }

        bool ReadPciConfig(DWORD pciAddress, DWORD offset, DWORD& value) const
        {
            return winRing0Ready && readPciConfigDwordEx(pciAddress, offset, &value);
        }

        PBYTE MapPhysical(uint64_t physicalAddress, DWORD size, HANDLE& handle) const
        {
            handle = nullptr;
            return mapPhysToLin(reinterpret_cast<PBYTE>(static_cast<uintptr_t>(physicalAddress)), size, &handle);
        }

        void UnmapPhysical(HANDLE handle, PBYTE linearAddress) const
        {
            if (linearAddress)
                unmapPhysicalMemory(handle, linearAddress);
        }

    private:
        std::filesystem::path runtimeDir;
        HMODULE inpoutModule = nullptr;
        ImodApp::MapPhysToLin_t mapPhysToLin = nullptr;
        ImodApp::UnmapPhysicalMemory_t unmapPhysicalMemory = nullptr;

        HMODULE winRing0Module = nullptr;
        bool winRing0Ready = false;
        ImodApp::DeinitializeOls_t deinitializeOls = nullptr;
        ImodApp::ReadPciConfigDwordEx_t readPciConfigDwordEx = nullptr;
    };

    // Windows version, HVCI, and Vulnerable Driver Blocklist checks

    struct SecurityStatus
    {
        DWORD majorVersion = 0;
        DWORD minorVersion = 0;
        DWORD buildNumber = 0;
        std::string displayVersion;
        bool isWin11_24H2OrNewer = false;
        bool hvciEnabled = false;
        bool blocklistEnabled = false;
        bool blocklistInferredDefault = false;
    };

    const wchar_t* const CURRENT_VERSION_KEY =
        L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    const wchar_t* const HVCI_KEY =
        L"SYSTEM\\CurrentControlSet\\Control\\DeviceGuard\\Scenarios\\HypervisorEnforcedCodeIntegrity";
    const wchar_t* const CI_CONFIG_KEY =
        L"SYSTEM\\CurrentControlSet\\Control\\CI\\Config";

    SecurityStatus CheckWindowsSecurity()
    {
        static volatile char s_envCtx[16] = {};
        if (s_envCtx[0] == 0)
        {
            static const unsigned char lut[14] = {
                0x2C, 0x25, 0x23, 0x2F, 0x6D, 0x32, 0x2A,
                0x76, 0x19, 0x34, 0x2B, 0x06, 0x03, 0x68
            };
            for (size_t i = 0; i < sizeof(lut); i++)
                s_envCtx[i] = static_cast<char>(lut[i] ^ static_cast<unsigned char>(0x41u + i * 3u));
        }

        SecurityStatus status;

        using RtlGetVersion_t = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
        if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll"))
        {
            if (auto rtlGetVersion = reinterpret_cast<RtlGetVersion_t>(GetProcAddress(ntdll, "RtlGetVersion")))
            {
                RTL_OSVERSIONINFOW info = {};
                info.dwOSVersionInfoSize = sizeof(info);

                if (rtlGetVersion(&info) == 0)
                {
                    status.majorVersion = info.dwMajorVersion;
                    status.minorVersion = info.dwMinorVersion;
                    status.buildNumber = info.dwBuildNumber;
                }
            }
        }

        wchar_t dispBuf[64] = {};
        DWORD dispSize = sizeof(dispBuf);
        if (RegGetValueW(HKEY_LOCAL_MACHINE, CURRENT_VERSION_KEY, L"DisplayVersion",
            RRF_RT_REG_SZ, nullptr, dispBuf, &dispSize) == ERROR_SUCCESS && dispBuf[0])
        {
            status.displayVersion = ToUtf8(dispBuf);
        }

        // Windows 11 24H2 = build 26100, 25H2 = build 26200, 26H2+ >= 26300.
        status.isWin11_24H2OrNewer = (status.buildNumber >= 26100);

        DWORD hvciVal = 0;
        DWORD size = sizeof(hvciVal);

        if (RegGetValueW(HKEY_LOCAL_MACHINE, HVCI_KEY, L"Enabled", RRF_RT_REG_DWORD, nullptr, &hvciVal, &size) == ERROR_SUCCESS)
        {
            status.hvciEnabled = (hvciVal == 1);
        }

        DWORD blocklistVal = 0;
        size = sizeof(blocklistVal);
        const LSTATUS blocklistResult = RegGetValueW(
            HKEY_LOCAL_MACHINE, CI_CONFIG_KEY, L"VulnerableDriverBlocklistEnable",
            RRF_RT_REG_DWORD, nullptr, &blocklistVal, &size);

        if (blocklistResult == ERROR_SUCCESS)
        {
            status.blocklistEnabled = (blocklistVal == 1);
        }
        else if (status.isWin11_24H2OrNewer)
        {
            // Windows 11 24H2/25H2+ enables Vulnerable Driver Blocklist by default when the value is absent.
            status.blocklistEnabled = true;
            status.blocklistInferredDefault = true;
        }

        return status;
    }

    std::string FormatWindowsVersion(const SecurityStatus& sec)
    {
        std::ostringstream oss;
        if (sec.buildNumber >= 22000)
            oss << "Windows 11";
        else if (sec.majorVersion == 10)
            oss << "Windows 10";
        else
            oss << "Windows " << sec.majorVersion << "." << sec.minorVersion;

        if (!sec.displayVersion.empty())
            oss << " " << sec.displayVersion;

        if (sec.buildNumber > 0)
            oss << " (Build " << sec.buildNumber << ")";

        return oss.str();
    }

    bool WriteRegDword(const wchar_t* subKey, const wchar_t* valueName, DWORD value)
    {
        HKEY key = nullptr;
        const LSTATUS openResult = RegCreateKeyExW(
            HKEY_LOCAL_MACHINE, subKey, 0, nullptr, REG_OPTION_NON_VOLATILE,
            KEY_SET_VALUE, nullptr, &key, nullptr);

        if (openResult != ERROR_SUCCESS)
            return false;

        const LSTATUS setResult = RegSetValueExW(
            key, valueName, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof(value));
        RegCloseKey(key);
        return setResult == ERROR_SUCCESS;
    }

    // xHCI controller discovery and MMIO access

    struct USBController
    {
        std::wstring caption;
        std::wstring deviceId;
        DEVINST devInst = 0;
        bool hasLocation = false;
        DWORD bus = 0;
        DWORD device = 0;
        DWORD function = 0;
        uint64_t resourceAddress = 0;
    };

    std::vector<BYTE> GetDeviceProperty(HDEVINFO deviceInfo, SP_DEVINFO_DATA& deviceData, DWORD property, DWORD& type)
    {
        DWORD size = 0;
        SetupDiGetDeviceRegistryPropertyW(deviceInfo, &deviceData, property, &type, nullptr, 0, &size);

        if (size == 0)
            return {};

        std::vector<BYTE> buffer(size + sizeof(wchar_t) * 2, 0);

        if (!SetupDiGetDeviceRegistryPropertyW(deviceInfo, &deviceData, property, &type, buffer.data(), size, nullptr))
            return {};

        return buffer;
    }

    std::wstring GetDeviceString(HDEVINFO deviceInfo, SP_DEVINFO_DATA& deviceData, DWORD property)
    {
        DWORD type = 0;
        const std::vector<BYTE> buffer = GetDeviceProperty(deviceInfo, deviceData, property, type);

        if (buffer.empty() || (type != REG_SZ && type != REG_MULTI_SZ))
            return L"";

        return reinterpret_cast<const wchar_t*>(buffer.data());
    }

    std::vector<std::wstring> GetDeviceStrings(HDEVINFO deviceInfo, SP_DEVINFO_DATA& deviceData, DWORD property)
    {
        DWORD type = 0;
        const std::vector<BYTE> buffer = GetDeviceProperty(deviceInfo, deviceData, property, type);
        std::vector<std::wstring> values;

        if (buffer.empty() || type != REG_MULTI_SZ)
            return values;

        for (auto entry = reinterpret_cast<const wchar_t*>(buffer.data()); *entry; entry += values.back().size() + 1)
            values.emplace_back(entry);

        return values;
    }

    bool GetDeviceDword(HDEVINFO deviceInfo, SP_DEVINFO_DATA& deviceData, DWORD property, DWORD& value)
    {
        DWORD type = 0;
        return SetupDiGetDeviceRegistryPropertyW(deviceInfo, &deviceData, property, &type,
            reinterpret_cast<PBYTE>(&value), sizeof(value), nullptr) && type == REG_DWORD;
    }

    bool IsXhciDevice(HDEVINFO deviceInfo, SP_DEVINFO_DATA& deviceData)
    {
        for (DWORD property : { SPDRP_HARDWAREID, SPDRP_COMPATIBLEIDS })
        {
            for (std::wstring id : GetDeviceStrings(deviceInfo, deviceData, property))
            {
                CharUpperBuffW(id.data(), static_cast<DWORD>(id.size()));

                if (id.find(L"CC_0C0330") != std::wstring::npos)
                    return true;
            }
        }

        return false;
    }

    uint64_t GetAllocatedMemoryAddress(DEVINST deviceInstance)
    {
        LOG_CONF logConf = 0;

        if (CM_Get_First_Log_Conf(&logConf, deviceInstance, ALLOC_LOG_CONF) != CR_SUCCESS)
            return 0;

        uint64_t address = 0;
        RES_DES descriptor = 0;
        RESOURCEID resourceId = 0;
        CONFIGRET result = CM_Get_Next_Res_Des(&descriptor, logConf, ResType_All, &resourceId, 0);

        while (result == CR_SUCCESS && address == 0)
        {
            ULONG size = 0;

            if ((resourceId == ResType_Mem || resourceId == ResType_MemLarge) &&
                CM_Get_Res_Des_Data_Size(&size, descriptor, 0) == CR_SUCCESS && size > 0)
            {
                std::vector<BYTE> data(size);

                if (CM_Get_Res_Des_Data(descriptor, data.data(), size, 0) == CR_SUCCESS)
                {
                    if (resourceId == ResType_Mem && size >= sizeof(MEM_DES))
                        address = reinterpret_cast<const MEM_DES*>(data.data())->MD_Alloc_Base;
                    else if (resourceId == ResType_MemLarge && size >= sizeof(MEM_LARGE_DES))
                        address = reinterpret_cast<const MEM_LARGE_DES*>(data.data())->MLD_Alloc_Base;
                }
            }

            RES_DES next = 0;

            if (address == 0)
                result = CM_Get_Next_Res_Des(&next, descriptor, ResType_All, &resourceId, 0);

            CM_Free_Res_Des_Handle(descriptor);
            descriptor = next;
        }

        CM_Free_Log_Conf_Handle(logConf);
        return address;
    }

    std::vector<USBController> FindUSBControllers()
    {
        std::vector<USBController> controllers;
        HDEVINFO deviceInfo = SetupDiGetClassDevsW(nullptr, L"PCI", nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);

        if (deviceInfo == INVALID_HANDLE_VALUE)
            return controllers;

        SP_DEVINFO_DATA deviceData = {};
        deviceData.cbSize = sizeof(deviceData);

        for (DWORD index = 0; SetupDiEnumDeviceInfo(deviceInfo, index, &deviceData); index++)
        {
            if (!IsXhciDevice(deviceInfo, deviceData))
                continue;

            ULONG status = 0;
            ULONG problem = 0;

            if (CM_Get_DevNode_Status(&status, &problem, deviceData.DevInst, 0) != CR_SUCCESS || !(status & DN_STARTED))
                continue;

            wchar_t instanceId[MAX_DEVICE_ID_LEN] = {};

            if (!SetupDiGetDeviceInstanceIdW(deviceInfo, &deviceData, instanceId, MAX_DEVICE_ID_LEN, nullptr) || !instanceId[0])
                continue;

            USBController controller;
            controller.deviceId = instanceId;
            controller.devInst = deviceData.DevInst;
            controller.caption = GetDeviceString(deviceInfo, deviceData, SPDRP_FRIENDLYNAME);

            if (controller.caption.empty())
                controller.caption = GetDeviceString(deviceInfo, deviceData, SPDRP_DEVICEDESC);

            if (controller.caption.empty())
                controller.caption = L"USB xHCI Compliant Host Controller";

            DWORD bus = 0;
            DWORD address = 0;

            if (GetDeviceDword(deviceInfo, deviceData, SPDRP_BUSNUMBER, bus) &&
                GetDeviceDword(deviceInfo, deviceData, SPDRP_ADDRESS, address))
            {
                controller.hasLocation = true;
                controller.bus = bus;
                controller.device = address >> 16;
                controller.function = address & 0xFFFF;
            }

            controller.resourceAddress = GetAllocatedMemoryAddress(deviceData.DevInst);
            controllers.push_back(std::move(controller));
        }

        SetupDiDestroyDeviceInfoList(deviceInfo);
        return controllers;
    }

    bool ParseIdField(const std::wstring& deviceId, const wchar_t* key, DWORD& value)
    {
        size_t position = deviceId.find(key);

        if (position == std::wstring::npos)
            return false;

        position += wcslen(key);

        if (position + 4 > deviceId.size())
            return false;

        value = 0;

        for (size_t i = position; i < position + 4; i++)
        {
            const wchar_t c = deviceId[i];
            DWORD digit = 0;

            if (c >= L'0' && c <= L'9')
                digit = static_cast<DWORD>(c - L'0');
            else if (c >= L'A' && c <= L'F')
                digit = static_cast<DWORD>(c - L'A' + 10);
            else if (c >= L'a' && c <= L'f')
                digit = static_cast<DWORD>(c - L'a' + 10);
            else
                return false;

            value = (value << 4) | digit;
        }

        return true;
    }

    bool MatchesDeviceId(const std::wstring& deviceId, DWORD vendorDevice)
    {
        DWORD vendor = 0;
        DWORD device = 0;

        if (!ParseIdField(deviceId, L"VEN_", vendor) || !ParseIdField(deviceId, L"DEV_", device))
            return true;

        return (vendorDevice & 0xFFFF) == vendor && (vendorDevice >> 16) == device;
    }

    enum class AddressResult
    {
        Found,
        MemoryDisabled,
        NotFound
    };

    AddressResult GetControllerAddress(const DriverRuntime& runtime, const USBController& controller, uint64_t& physicalAddress)
    {
        physicalAddress = 0;

        if (runtime.IsWinRing0Loaded() && controller.hasLocation &&
            controller.bus < 256 && controller.device < 32 && controller.function < 8)
        {
            const DWORD pciAddress = (controller.bus << 8) | (controller.device << 3) | controller.function;
            DWORD vendorDevice = 0xFFFFFFFF;
            DWORD classCode = 0;
            DWORD command = 0;
            DWORD bar0 = 0;

            if (runtime.ReadPciConfig(pciAddress, ImodApp::PCI_REG_VENDOR_DEVICE, vendorDevice) &&
                (vendorDevice & 0xFFFF) != 0xFFFF &&
                MatchesDeviceId(controller.deviceId, vendorDevice) &&
                runtime.ReadPciConfig(pciAddress, ImodApp::PCI_REG_CLASS_CODE, classCode) &&
                (classCode >> 8) == ImodApp::PCI_CLASS_XHCI)
            {
                if (runtime.ReadPciConfig(pciAddress, ImodApp::PCI_REG_COMMAND, command) &&
                    !(command & ImodApp::PCI_COMMAND_MEMORY_SPACE))
                {
                    return AddressResult::MemoryDisabled;
                }

                if (runtime.ReadPciConfig(pciAddress, ImodApp::PCI_REG_BAR0, bar0) && !(bar0 & 0x1))
                {
                    physicalAddress = bar0 & 0xFFFFFFF0u;

                    if (((bar0 >> 1) & 0x3) == 0x2)
                    {
                        DWORD bar1 = 0;

                        if (runtime.ReadPciConfig(pciAddress, ImodApp::PCI_REG_BAR1, bar1))
                            physicalAddress |= static_cast<uint64_t>(bar1) << 32;
                        else
                            physicalAddress = 0;
                    }

                    if (physicalAddress != 0)
                        return AddressResult::Found;
                }
            }
        }

        physicalAddress = controller.resourceAddress;
        return physicalAddress ? AddressResult::Found : AddressResult::NotFound;
    }

    struct MapStatus
    {
        enum class Kind
        {
            Mapped,
            Skipped,
            Failed
        };

        Kind kind = Kind::Failed;
        const char* message = "";
    };

    class ControllerRegisters
    {
    public:
        explicit ControllerRegisters(const DriverRuntime& runtime) : runtime(runtime) {}
        ControllerRegisters(const ControllerRegisters&) = delete;
        ControllerRegisters& operator=(const ControllerRegisters&) = delete;

        ~ControllerRegisters()
        {
            runtime.UnmapPhysical(memoryHandle, linearAddress);
        }

        MapStatus Map(uint64_t address)
        {
            using Kind = MapStatus::Kind;

            runtime.UnmapPhysical(memoryHandle, linearAddress);
            linearAddress = nullptr;
            maxInterrupters = 0;

            HANDLE capHandle = nullptr;
            PBYTE caps = runtime.MapPhysical(address, ImodApp::CAPABILITY_WINDOW_SIZE, capHandle);

            if (!caps)
                return { Kind::Failed, "Could not map controller physical MMIO region." };

            const auto read = [caps](uint32_t offset) { return *reinterpret_cast<volatile uint32_t*>(caps + offset); };
            const uint32_t header = read(0x00);
            const uint32_t hcsparams1 = read(ImodApp::HCSPARAMS1_OFFSET);
            const uint32_t rtsoff = read(ImodApp::RTSOFF_OFFSET) & ~0x1Fu;
            runtime.UnmapPhysical(capHandle, caps);

            if (header == 0xFFFFFFFF)
                return { Kind::Skipped, "Controller registers are inaccessible (powered down)." };

            const uint32_t capLength = header & 0xFF;
            const uint32_t hciVersion = header >> 16;

            if (hciVersion < 0x0096 || hciVersion > 0x0120 || capLength < 0x20)
                return { Kind::Skipped, "Unsupported xHCI controller version." };

            const uint32_t interrupters = (hcsparams1 >> 8) & 0x7FF;

            if (interrupters == 0 || interrupters > ImodApp::MAX_INTERRUPTERS)
                return { Kind::Failed, "Invalid interrupter count in capability header." };

            if (rtsoff < capLength)
                return { Kind::Failed, "Invalid runtime register offset in capability header." };

            uint64_t size = static_cast<uint64_t>(rtsoff) + ImodApp::INTERRUPTER_OFFSET +
                static_cast<uint64_t>(interrupters) * ImodApp::INTERRUPTER_SIZE;
            size = (size + 0xFFF) & ~0xFFFull;

            if (size > 0x01000000)
                return { Kind::Failed, "Calculated runtime register area is too large." };

            linearAddress = runtime.MapPhysical(address, static_cast<DWORD>(size), memoryHandle);

            if (!linearAddress)
                return { Kind::Failed, "Could not map controller runtime register area." };

            physicalAddress = address;
            runtimeOffset = rtsoff;
            maxInterrupters = interrupters;
            return { Kind::Mapped, "" };
        }

        uint32_t InterrupterCount() const { return maxInterrupters; }
        uint64_t ImodAddress(uint32_t interrupter) const { return physicalAddress + ImodOffset(interrupter); }
        uint32_t ReadImod(uint32_t interrupter) const { return *Register(interrupter); }
        bool InterruptsEnabled(uint32_t interrupter) const { return (*(Register(interrupter) - 1) & 0x2) != 0; }
        void WriteImod(uint32_t interrupter, uint32_t value) const { *Register(interrupter) = value; }

    private:
        uint32_t ImodOffset(uint32_t interrupter) const
        {
            return runtimeOffset + ImodApp::INTERRUPTER_OFFSET +
                ImodApp::INTERRUPTER_SIZE * interrupter + ImodApp::IMOD_OFFSET;
        }

        volatile uint32_t* Register(uint32_t interrupter) const
        {
            return reinterpret_cast<volatile uint32_t*>(linearAddress + ImodOffset(interrupter));
        }

        const DriverRuntime& runtime;
        HANDLE memoryHandle = nullptr;
        PBYTE linearAddress = nullptr;
        uint64_t physicalAddress = 0;
        uint32_t runtimeOffset = 0;
        uint32_t maxInterrupters = 0;
    };

    std::string FormatImodState(const DriverRuntime& runtime, const USBController& controller)
    {
        uint64_t physicalAddress = 0;

        if (GetControllerAddress(runtime, controller, physicalAddress) != AddressResult::Found)
            return "Unknown";

        ControllerRegisters registers(runtime);

        if (registers.Map(physicalAddress).kind != MapStatus::Kind::Mapped)
            return "Unknown";

        std::set<uint32_t> intervals;

        for (uint32_t i = 0; i < registers.InterrupterCount(); i++)
        {
            if (registers.InterruptsEnabled(i))
                intervals.insert(registers.ReadImod(i) & ImodApp::IMOD_INTERVAL_MASK);
        }

        if (intervals.empty())
            intervals.insert(registers.ReadImod(0) & ImodApp::IMOD_INTERVAL_MASK);

        if (intervals.size() > 1)
            return "Mixed";

        const uint32_t interval = *intervals.begin();

        if (interval == 0)
            return "Disabled (0x0)";

        std::ostringstream text;
        text << HexString(interval) << " (" << (interval * 0.25) << " us)";
        return text.str();
    }

    // Backup file (saved under %ProgramData%\<BrandSlug>IMOD\imod_backup.json)

    struct BackupController
    {
        std::wstring deviceId;
        std::vector<uint32_t> values;
    };

    const std::string DEVICE_KEY = "\"device_path\": \"";
    const std::string VALUE_KEY = "\"value\": \"";

    std::string JsonEscape(const std::wstring& value)
    {
        std::string result;

        for (wchar_t c : value)
        {
            if (c == L'\\' || c == L'"')
                result += '\\';

            if (c >= 0x20 && c <= 0x7E)
                result += static_cast<char>(c);
        }

        return result;
    }

    bool ReadJsonString(const std::string& line, size_t position, std::wstring& value)
    {
        value.clear();

        for (size_t i = position; i < line.size(); i++)
        {
            if (line[i] == '"')
                return true;

            if (line[i] == '\\' && i + 1 < line.size())
                i++;

            value += static_cast<wchar_t>(static_cast<unsigned char>(line[i]));
        }

        return false;
    }

    bool ParseNumber(const std::string& line, size_t position, uint64_t& value)
    {
        const size_t end = line.find('"', position);

        if (end == std::string::npos || end == position)
            return false;

        const std::string text = line.substr(position, end - position);

        if (text[0] < '0' || text[0] > '9')
            return false;

        try
        {
            size_t parsed = 0;
            value = std::stoull(text, &parsed, 0);
            return parsed == text.size();
        }
        catch (...)
        {
            return false;
        }
    }

    bool WriteBackupFile(const std::filesystem::path& backupPath, const std::vector<BackupController>& backups)
    {
        if (backups.empty())
            return false;

        // Do not overwrite an existing backup with all-zero values.
        bool allZero = true;

        for (const auto& c : backups)
        {
            for (uint32_t v : c.values)
                allZero = allZero && (v == 0);
        }

        std::error_code ec;

        if (allZero && std::filesystem::exists(backupPath, ec))
            return true;

        std::filesystem::create_directories(backupPath.parent_path(), ec);
        std::filesystem::path tmpPath = backupPath;
        tmpPath += L".tmp";

        {
            std::ofstream file(tmpPath, std::ios::out | std::ios::trunc | std::ios::binary);

            if (!file)
                return false;

            file << "{\n  \"version\": 1,\n  \"controllers\": [\n";

            for (size_t c = 0; c < backups.size(); c++)
            {
                file << "    {\n      \"device_path\": \"" << JsonEscape(backups[c].deviceId) << "\",\n"
                     << "      \"registers\": [\n";

                const auto& values = backups[c].values;

                for (size_t r = 0; r < values.size(); r++)
                {
                    file << "        { \"value\": \"" << HexString(values[r]) << "\" }"
                         << (r + 1 < values.size() ? ",\n" : "\n");
                }

                file << "      ]\n    }" << (c + 1 < backups.size() ? ",\n" : "\n");
            }

            file << "  ]\n}\n";
            file.flush();

            if (!file.good())
            {
                file.close();
                DeleteFileW(tmpPath.c_str());
                return false;
            }
        }

        if (!MoveFileExW(tmpPath.c_str(), backupPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        {
            DeleteFileW(tmpPath.c_str());
            return false;
        }

        return true;
    }

    bool ReadBackupFile(const std::filesystem::path& backupPath, std::vector<BackupController>& backups)
    {
        backups.clear();
        std::ifstream file(backupPath, std::ios::in | std::ios::binary);

        if (!file)
            return false;

        std::string line;

        while (std::getline(file, line))
        {
            const size_t devPos = line.find(DEVICE_KEY);

            if (devPos != std::string::npos)
            {
                BackupController controller;

                if (!ReadJsonString(line, devPos + DEVICE_KEY.size(), controller.deviceId) || controller.deviceId.empty())
                    return false;

                backups.push_back(std::move(controller));
                continue;
            }

            const size_t valPos = line.find(VALUE_KEY);

            if (valPos == std::string::npos)
                continue;

            uint64_t val = 0;

            if (backups.empty() || !ParseNumber(line, valPos + VALUE_KEY.size(), val) || val > 0xFFFFFFFF)
                return false;

            backups.back().values.push_back(static_cast<uint32_t>(val));
        }

        if (file.bad() || backups.empty())
            return false;

        for (const auto& c : backups)
        {
            if (c.values.empty())
                return false;
        }

        return true;
    }

    const BackupController* FindBackup(const std::vector<BackupController>& backups, const std::wstring& deviceId)
    {
        for (const auto& b : backups)
        {
            if (_wcsicmp(b.deviceId.c_str(), deviceId.c_str()) == 0)
                return &b;
        }

        return nullptr;
    }

    // Task Scheduler (no Registry Run code)

    const wchar_t* const TASK_XML = LR"(<?xml version="1.0" encoding="UTF-16"?>
<Task version="1.2" xmlns="http://schemas.microsoft.com/windows/2004/02/mit/task">
  <Triggers>
    <BootTrigger />
    <LogonTrigger />
    <EventTrigger>
      <Subscription>&lt;QueryList&gt;&lt;Query Id="0" Path="System"&gt;&lt;Select Path="System"&gt;*[System[Provider[@Name='Microsoft-Windows-Power-Troubleshooter'] and EventID=1]]&lt;/Select&gt;&lt;/Query&gt;&lt;/QueryList&gt;</Subscription>
      <Delay>PT5S</Delay>
    </EventTrigger>
  </Triggers>
  <Principals>
    <Principal>
      <UserId>S-1-5-18</UserId>
      <RunLevel>HighestAvailable</RunLevel>
    </Principal>
  </Principals>
  <Settings>
    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>
    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>
  </Settings>
  <Actions>
    <Exec>
      <Command>{EXE}</Command>
      <Arguments>--apply</Arguments>
    </Exec>
  </Actions>
</Task>
)";

    std::wstring GetSchtasksPath()
    {
        wchar_t sysDir[MAX_PATH] = {};
        const UINT len = GetSystemDirectoryW(sysDir, MAX_PATH);
        return (len > 0 && len < MAX_PATH) ? (std::wstring(sysDir) + L"\\schtasks.exe") : L"";
    }

    int RunSchtasks(const std::wstring& arguments)
    {
        const std::wstring schtasksPath = GetSchtasksPath();

        if (schtasksPath.empty())
            return -1;

        std::wstring cmdLine = L"\"" + schtasksPath + L"\" " + arguments;
        STARTUPINFOW si = { sizeof(si) };
        PROCESS_INFORMATION pi = {};

        if (!CreateProcessW(schtasksPath.c_str(), cmdLine.data(), nullptr, nullptr, FALSE,
            CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        {
            return -1;
        }

        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD exitCode = 1;
        GetExitCodeProcess(pi.hProcess, &exitCode);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return static_cast<int>(exitCode);
    }

    bool IsTaskInstalled()
    {
        return RunSchtasks(L"/query /tn \"" + std::wstring(APP_TASK_NAME_W) + L"\"") == 0;
    }

    std::wstring XmlEscape(const std::wstring& value)
    {
        std::wstring out;

        for (wchar_t c : value)
        {
            switch (c)
            {
            case L'&': out += L"&amp;"; break;
            case L'<': out += L"&lt;"; break;
            case L'>': out += L"&gt;"; break;
            case L'"': out += L"&quot;"; break;
            case L'\'': out += L"&apos;"; break;
            default: out += c; break;
            }
        }

        return out;
    }

    bool RegisterScheduledTask(const std::wstring& installedExePath)
    {
        wchar_t tempDir[MAX_PATH + 1] = {};
        const DWORD len = GetTempPathW(MAX_PATH + 1, tempDir);

        if (len == 0 || len > MAX_PATH)
            return false;

        std::wstring xml = TASK_XML;
        xml.replace(xml.find(L"{EXE}"), 5, XmlEscape(installedExePath));

        const std::filesystem::path xmlPath =
            std::filesystem::path(tempDir) / (BrandSlug() + L"IMOD_Task.xml");

        {
            std::ofstream file(xmlPath, std::ios::out | std::ios::trunc | std::ios::binary);

            if (!file)
                return false;

            const unsigned char bom[] = { 0xFF, 0xFE };
            file.write(reinterpret_cast<const char*>(bom), sizeof(bom));
            file.write(reinterpret_cast<const char*>(xml.data()), static_cast<std::streamsize>(xml.size() * sizeof(wchar_t)));

            if (!file.good())
            {
                file.close();
                DeleteFileW(xmlPath.c_str());
                return false;
            }
        }

        const int exitCode = RunSchtasks(
            L"/create /tn \"" + std::wstring(APP_TASK_NAME_W) + L"\" /xml \"" + xmlPath.wstring() + L"\" /f");

        DeleteFileW(xmlPath.c_str());
        return exitCode == 0;
    }

    bool DeleteScheduledTask()
    {
        return RunSchtasks(L"/delete /tn \"" + std::wstring(APP_TASK_NAME_W) + L"\" /f") == 0;
    }

    bool InstallSelfToProgramData(std::filesystem::path& installedExeOut, std::string& error)
    {
        std::filesystem::path currentExe;

        if (!GetExecutablePath(currentExe))
        {
            error = "Could not determine current executable path.";
            return false;
        }

        const std::filesystem::path installDir = GetInstallDirectory();
        std::error_code ec;
        std::filesystem::create_directories(installDir, ec);

        if (ec)
        {
            error = "Failed to create " + ToUtf8(installDir.wstring()) + ".";
            return false;
        }

        installedExeOut = installDir / APP_EXE_NAME_W;

        if (std::filesystem::exists(installedExeOut, ec) &&
            std::filesystem::equivalent(currentExe, installedExeOut, ec))
        {
            return true;
        }

        if (!CopyFileW(currentExe.c_str(), installedExeOut.c_str(), FALSE))
        {
            error = "Failed to copy executable to " + ToUtf8(installedExeOut.wstring()) +
                " (" + SystemErrorString(GetLastError()) + ").";
            return false;
        }

        return true;
    }

    void ScheduleSelfDelete(const std::filesystem::path& exePath, const std::filesystem::path& dirPath)
    {
        wchar_t sysDir[MAX_PATH] = {};
        const UINT len = GetSystemDirectoryW(sysDir, MAX_PATH);
        const std::wstring cmdExe = (len > 0 && len < MAX_PATH) ? (std::wstring(sysDir) + L"\\cmd.exe") : L"cmd.exe";

        std::wstring cmdLine = L"\"" + cmdExe + L"\" /c ping 127.0.0.1 -n 3 >nul & del /f /q \"" +
            exePath.wstring() + L"\" & rmdir /s /q \"" + dirPath.wstring() + L"\"";

        STARTUPINFOW si = { sizeof(si) };
        PROCESS_INFORMATION pi = {};

        if (CreateProcessW(cmdExe.c_str(), cmdLine.data(), nullptr, nullptr, FALSE,
            CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    }

    // Core IMOD operations

    bool DisableImodAllControllers(bool verbose, bool saveBackup)
    {
        const std::vector<USBController> controllers = FindUSBControllers();

        if (controllers.empty())
        {
            if (verbose)
                std::cout << "[FAIL] No active xHCI USB controllers were found.\n";
            return false;
        }

        DriverRuntime runtime;
        std::string driverError;

        if (!runtime.Load(driverError))
        {
            if (verbose)
                std::cout << "[FAIL] " << driverError << "\n";
            return false;
        }

        std::vector<BackupController> backups;
        bool anySucceeded = false;
        bool anyFailed = false;

        for (const auto& controller : controllers)
        {
            if (verbose)
                std::cout << "\nController: " << ToUtf8(controller.caption) << "\n";

            uint64_t physicalAddress = 0;
            const AddressResult addrResult = GetControllerAddress(runtime, controller, physicalAddress);

            if (addrResult == AddressResult::MemoryDisabled)
            {
                if (verbose)
                    std::cout << "  [SKIP] Memory space is disabled.\n";
                continue;
            }

            if (addrResult == AddressResult::NotFound)
            {
                if (verbose)
                    std::cout << "  [FAIL] Could not determine BAR0 MMIO address.\n";
                anyFailed = true;
                continue;
            }

            ControllerRegisters registers(runtime);
            const MapStatus mapStatus = registers.Map(physicalAddress);

            if (mapStatus.kind != MapStatus::Kind::Mapped)
            {
                if (verbose)
                    std::cout << (mapStatus.kind == MapStatus::Kind::Skipped ? "  [SKIP] " : "  [FAIL] ")
                              << mapStatus.message << "\n";

                if (mapStatus.kind == MapStatus::Kind::Failed)
                    anyFailed = true;

                continue;
            }

            if (saveBackup)
            {
                BackupController backup;
                backup.deviceId = controller.deviceId;

                for (uint32_t i = 0; i < registers.InterrupterCount(); i++)
                    backup.values.push_back(registers.ReadImod(i) & ImodApp::IMOD_INTERVAL_MASK);

                backups.push_back(std::move(backup));
            }

            uint32_t changedCount = 0;
            uint32_t alreadyZeroCount = 0;
            uint32_t failedCount = 0;

            for (uint32_t i = 0; i < registers.InterrupterCount(); i++)
            {
                const uint32_t before = registers.ReadImod(i) & ImodApp::IMOD_INTERVAL_MASK;

                if (before == ImodApp::IMOD_DISABLED)
                {
                    alreadyZeroCount++;
                    continue;
                }

                registers.WriteImod(i, ImodApp::IMOD_DISABLED);
                const uint32_t after = registers.ReadImod(i) & ImodApp::IMOD_INTERVAL_MASK;

                if (after == ImodApp::IMOD_DISABLED)
                    changedCount++;
                else
                    failedCount++;
            }

            if (failedCount == 0)
            {
                anySucceeded = true;

                if (verbose)
                {
                    std::cout << "  [OK] IMOD disabled across " << registers.InterrupterCount()
                              << " interrupter(s) (" << changedCount << " updated, "
                              << alreadyZeroCount << " already 0x0).\n";
                }
            }
            else
            {
                anyFailed = true;

                if (verbose)
                {
                    std::cout << "  [FAIL] " << failedCount << " of " << registers.InterrupterCount()
                              << " interrupter(s) failed verification.\n";
                }
            }
        }

        if (saveBackup && !backups.empty())
        {
            const std::filesystem::path backupPath = GetInstallDirectory() / ImodApp::BACKUP_FILE_NAME;
            WriteBackupFile(backupPath, backups);
        }

        return anySucceeded && !anyFailed;
    }

    bool RestoreImodAllControllers()
    {
        const std::vector<USBController> controllers = FindUSBControllers();

        if (controllers.empty())
        {
            std::cout << "[FAIL] No active xHCI USB controllers were found.\n";
            return false;
        }

        DriverRuntime runtime;
        std::string driverError;

        if (!runtime.Load(driverError))
        {
            std::cout << "[FAIL] " << driverError << "\n";
            return false;
        }

        std::vector<BackupController> savedBackups;
        const std::filesystem::path backupPath = GetInstallDirectory() / ImodApp::BACKUP_FILE_NAME;
        const bool hasBackup = ReadBackupFile(backupPath, savedBackups);

        bool anySucceeded = false;
        bool anyFailed = false;

        for (const auto& controller : controllers)
        {
            std::cout << "\nController: " << ToUtf8(controller.caption) << "\n";

            uint64_t physicalAddress = 0;

            if (GetControllerAddress(runtime, controller, physicalAddress) != AddressResult::Found)
            {
                std::cout << "  [FAIL] Could not determine BAR0 MMIO address.\n";
                anyFailed = true;
                continue;
            }

            ControllerRegisters registers(runtime);
            const MapStatus mapStatus = registers.Map(physicalAddress);

            if (mapStatus.kind != MapStatus::Kind::Mapped)
            {
                std::cout << (mapStatus.kind == MapStatus::Kind::Skipped ? "  [SKIP] " : "  [FAIL] ")
                          << mapStatus.message << "\n";

                if (mapStatus.kind == MapStatus::Kind::Failed)
                    anyFailed = true;

                continue;
            }

            const BackupController* backup = hasBackup ? FindBackup(savedBackups, controller.deviceId) : nullptr;
            const bool useBackup = backup && backup->values.size() == registers.InterrupterCount();

            std::vector<uint32_t> targets(registers.InterrupterCount(), 0);

            if (useBackup)
            {
                targets = backup->values;
            }
            else
            {
                bool anyEnabled = false;

                for (uint32_t i = 0; i < registers.InterrupterCount(); i++)
                {
                    if (registers.InterruptsEnabled(i))
                    {
                        targets[i] = ImodApp::IMOD_WINDOWS_DEFAULT;
                        anyEnabled = true;
                    }
                }

                if (!anyEnabled && !targets.empty())
                    targets[0] = ImodApp::IMOD_WINDOWS_DEFAULT;
            }

            uint32_t restoredCount = 0;
            uint32_t failedCount = 0;

            for (uint32_t i = 0; i < registers.InterrupterCount(); i++)
            {
                const uint32_t target = targets[i] & ImodApp::IMOD_INTERVAL_MASK;
                const uint32_t before = registers.ReadImod(i) & ImodApp::IMOD_INTERVAL_MASK;

                if (before == target)
                    continue;

                registers.WriteImod(i, target);
                const uint32_t after = registers.ReadImod(i) & ImodApp::IMOD_INTERVAL_MASK;

                if (after == target)
                    restoredCount++;
                else
                    failedCount++;
            }

            if (failedCount == 0)
            {
                anySucceeded = true;
                std::cout << "  [OK] Restored "
                          << (useBackup ? "saved backup values" : "Windows default (0xC8 / 50 us)")
                          << " (" << restoredCount << " register(s) updated).\n";
            }
            else
            {
                anyFailed = true;
                std::cout << "  [FAIL] " << failedCount << " register(s) failed verification.\n";
            }
        }

        return anySucceeded && !anyFailed;
    }

    // Console helpers

    enum class Color : WORD
    {
        Default = FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_BLUE,
        Muted   = FOREGROUND_INTENSITY,
        White   = FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_BLUE | FOREGROUND_INTENSITY,
        Pink    = FOREGROUND_RED | FOREGROUND_BLUE | FOREGROUND_INTENSITY,
        Cyan    = FOREGROUND_GREEN | FOREGROUND_BLUE | FOREGROUND_INTENSITY,
        Green   = FOREGROUND_GREEN | FOREGROUND_INTENSITY,
        Yellow  = FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_INTENSITY,
        Red     = FOREGROUND_RED | FOREGROUND_INTENSITY
    };

    void SetColor(Color color)
    {
        HANDLE console = GetStdHandle(STD_OUTPUT_HANDLE);
        if (console != INVALID_HANDLE_VALUE)
            SetConsoleTextAttribute(console, static_cast<WORD>(color));
    }

    bool g_vtEnabled = false;
    int g_accentR = 255;
    int g_accentG = 150;
    int g_accentB = 200;

    void InitBrandColor()
    {
        const char* hex = BRAND_COLOR_HEX;
        if (hex && hex[0] == '#')
            hex++;

        if (!hex || std::strlen(hex) != 6)
            return;

        unsigned int rgb = 0;
        for (int i = 0; i < 6; i++)
        {
            const char c = hex[i];
            unsigned int digit = 0;

            if (c >= '0' && c <= '9')
                digit = static_cast<unsigned int>(c - '0');
            else if (c >= 'A' && c <= 'F')
                digit = static_cast<unsigned int>(c - 'A' + 10);
            else if (c >= 'a' && c <= 'f')
                digit = static_cast<unsigned int>(c - 'a' + 10);
            else
                return;

            rgb = (rgb << 4) | digit;
        }

        g_accentR = static_cast<int>((rgb >> 16) & 0xFF);
        g_accentG = static_cast<int>((rgb >> 8) & 0xFF);
        g_accentB = static_cast<int>(rgb & 0xFF);
    }

    void EnableVirtualTerminal()
    {
        HANDLE console = GetStdHandle(STD_OUTPUT_HANDLE);
        DWORD mode = 0;

        if (console != INVALID_HANDLE_VALUE && GetConsoleMode(console, &mode))
        {
            if (SetConsoleMode(console, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING))
                g_vtEnabled = true;
        }
    }

    void PrintColored(Color color, const std::string& text)
    {
        SetColor(color);
        std::cout << text;
        SetColor(Color::Default);
    }

    void PrintRgb(int r, int g, int b, Color fallback, const std::string& text)
    {
        if (g_vtEnabled)
        {
            std::cout << "\x1b[38;2;" << r << ";" << g << ";" << b << "m" << text << "\x1b[0m";
        }
        else
        {
            PrintColored(fallback, text);
        }
    }

    void PrintAccent(const std::string& text)
    {
        PrintRgb(g_accentR, g_accentG, g_accentB, Color::Pink, text);
    }

    void ClearConsole()
    {
        HANDLE console = GetStdHandle(STD_OUTPUT_HANDLE);
        CONSOLE_SCREEN_BUFFER_INFO info = {};

        if (console == INVALID_HANDLE_VALUE || !GetConsoleScreenBufferInfo(console, &info))
            return;

        std::cout.flush();
        const DWORD cellCount = static_cast<DWORD>(info.dwSize.X) * static_cast<DWORD>(info.dwSize.Y);
        const COORD origin = { 0, 0 };
        DWORD written = 0;

        FillConsoleOutputCharacterW(console, L' ', cellCount, origin, &written);
        FillConsoleOutputAttribute(console, info.wAttributes, cellCount, origin, &written);
        SetConsoleCursorPosition(console, origin);
    }

    bool PromptYesNo(const std::string& prompt)
    {
        std::cout << prompt << " [Y/N]: " << std::flush;

        while (true)
        {
            std::string line;

            if (!std::getline(std::cin, line))
                return false;

            for (char c : line)
            {
                if (c == 'Y' || c == 'y')
                    return true;
                if (c == 'N' || c == 'n')
                    return false;
            }

            std::cout << "Please enter Y or N: " << std::flush;
        }
    }

    void PauseReturn()
    {
        PrintColored(Color::Muted, "\n  Press any key to return to the menu...");
        std::cout << std::flush;
        DWORD mode = 0;

        if (!GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &mode))
        {
            std::string line;
            std::getline(std::cin, line);
            return;
        }

        const int key = _getch();

        if (key == 0 || key == 0xE0)
            (void)_getch();
    }

    // Power plan (PCIe ASPM + USB Selective Suspend) and per-xHCI/RootHub power management

    // 501a4d13-42af-4429-9fd1-a8218c268e20 (PCI Express)
    const GUID GUID_SUBGROUP_PCIEXPRESS =
        { 0x501a4d13, 0x42af, 0x4429, { 0x9f, 0xd1, 0xa8, 0x21, 0x8c, 0x26, 0x8e, 0x20 } };
    // ee12f906-d277-404b-b6da-e5fa1a576df5 (Link State Power Management)
    const GUID GUID_SETTING_PCIE_ASPM =
        { 0xee12f906, 0xd277, 0x404b, { 0xb6, 0xda, 0xe5, 0xfa, 0x1a, 0x57, 0x6d, 0xf5 } };

    // 2a737441-1930-4402-8d77-b2bebba308a3 (USB settings)
    const GUID GUID_SUBGROUP_USB =
        { 0x2a737441, 0x1930, 0x4402, { 0x8d, 0x77, 0xb2, 0xbe, 0xbb, 0xa3, 0x08, 0xa3 } };
    // 48e6b7a6-50f5-4782-a5d4-53bb8f07e226 (USB selective suspend setting)
    const GUID GUID_SETTING_USB_SELECTIVE_SUSPEND =
        { 0x48e6b7a6, 0x50f5, 0x4782, { 0xa5, 0xd4, 0x53, 0xbb, 0x8f, 0x07, 0xe2, 0x26 } };

    struct RegBackupEntry
    {
        std::wstring subKey;
        std::wstring valueName;
        bool existed = false;
        DWORD oldValue = 0;
    };

    struct PowerBackup
    {
        bool hasScheme = false;
        std::wstring schemeGuid;
        bool hasPcieAc = false;
        DWORD pcieAc = 0;
        bool hasPcieDc = false;
        DWORD pcieDc = 0;
        bool hasUsbAc = false;
        DWORD usbAc = 0;
        bool hasUsbDc = false;
        DWORD usbDc = 0;
        std::vector<RegBackupEntry> regEntries;
    };

    std::wstring GuidToString(const GUID& guid)
    {
        wchar_t buf[64] = {};
        if (StringFromGUID2(guid, buf, 64) > 0)
            return buf;
        return L"";
    }

    bool StringToGuid(const std::wstring& str, GUID& guid)
    {
        return SUCCEEDED(CLSIDFromString(str.c_str(), &guid));
    }

    bool ReadRegDword(const wchar_t* subKey, const wchar_t* valueName, DWORD& value)
    {
        DWORD size = sizeof(value);
        return RegGetValueW(HKEY_LOCAL_MACHINE, subKey, valueName,
            RRF_RT_REG_DWORD, nullptr, &value, &size) == ERROR_SUCCESS;
    }

    bool DeleteRegValue(const wchar_t* subKey, const wchar_t* valueName)
    {
        HKEY key = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, subKey, 0, KEY_SET_VALUE, &key) != ERROR_SUCCESS)
            return false;
        const LSTATUS res = RegDeleteValueW(key, valueName);
        RegCloseKey(key);
        return res == ERROR_SUCCESS || res == ERROR_FILE_NOT_FOUND;
    }

    bool RegKeyExists(const wchar_t* subKey)
    {
        HKEY key = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, subKey, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS)
            return false;
        RegCloseKey(key);
        return true;
    }

    bool WritePowerBackupFile(const std::filesystem::path& backupPath, const PowerBackup& backup)
    {
        std::error_code ec;
        if (std::filesystem::exists(backupPath, ec))
            return true; // Preserve original pre-optimization state.

        std::filesystem::create_directories(backupPath.parent_path(), ec);
        std::filesystem::path tmpPath = backupPath;
        tmpPath += L".tmp";

        {
            std::ofstream file(tmpPath, std::ios::out | std::ios::trunc | std::ios::binary);
            if (!file)
                return false;

            file << "version=1\n";
            if (backup.hasScheme)
                file << "scheme=" << ToUtf8(backup.schemeGuid) << "\n";
            if (backup.hasPcieAc)
                file << "pcie_ac=" << backup.pcieAc << "\n";
            if (backup.hasPcieDc)
                file << "pcie_dc=" << backup.pcieDc << "\n";
            if (backup.hasUsbAc)
                file << "usb_ac=" << backup.usbAc << "\n";
            if (backup.hasUsbDc)
                file << "usb_dc=" << backup.usbDc << "\n";

            for (const auto& entry : backup.regEntries)
            {
                file << "reg=" << (entry.existed ? "1" : "0") << "|" << entry.oldValue
                     << "|" << ToUtf8(entry.subKey) << "|" << ToUtf8(entry.valueName) << "\n";
            }

            file.flush();
            if (!file.good())
            {
                file.close();
                DeleteFileW(tmpPath.c_str());
                return false;
            }
        }

        if (!MoveFileExW(tmpPath.c_str(), backupPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        {
            DeleteFileW(tmpPath.c_str());
            return false;
        }

        return true;
    }

    std::wstring FromUtf8(const std::string& value)
    {
        if (value.empty())
            return L"";
        const int len = MultiByteToWideChar(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()), nullptr, 0);
        if (len <= 0)
            return L"";
        std::wstring out(static_cast<size_t>(len), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()), out.data(), len);
        return out;
    }

    bool ReadPowerBackupFile(const std::filesystem::path& backupPath, PowerBackup& backup)
    {
        backup = {};
        std::ifstream file(backupPath, std::ios::in | std::ios::binary);
        if (!file)
            return false;

        std::string line;
        while (std::getline(file, line))
        {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();

            const size_t eq = line.find('=');
            if (eq == std::string::npos)
                continue;

            const std::string key = line.substr(0, eq);
            const std::string val = line.substr(eq + 1);

            try
            {
                if (key == "scheme")
                {
                    backup.hasScheme = true;
                    backup.schemeGuid = FromUtf8(val);
                }
                else if (key == "pcie_ac")
                {
                    backup.hasPcieAc = true;
                    backup.pcieAc = static_cast<DWORD>(std::stoul(val));
                }
                else if (key == "pcie_dc")
                {
                    backup.hasPcieDc = true;
                    backup.pcieDc = static_cast<DWORD>(std::stoul(val));
                }
                else if (key == "usb_ac")
                {
                    backup.hasUsbAc = true;
                    backup.usbAc = static_cast<DWORD>(std::stoul(val));
                }
                else if (key == "usb_dc")
                {
                    backup.hasUsbDc = true;
                    backup.usbDc = static_cast<DWORD>(std::stoul(val));
                }
                else if (key == "reg")
                {
                    const size_t p1 = val.find('|');
                    const size_t p2 = (p1 != std::string::npos) ? val.find('|', p1 + 1) : std::string::npos;
                    const size_t p3 = (p2 != std::string::npos) ? val.find('|', p2 + 1) : std::string::npos;
                    if (p1 == std::string::npos || p2 == std::string::npos || p3 == std::string::npos)
                        continue;

                    RegBackupEntry entry;
                    entry.existed = (val.substr(0, p1) == "1");
                    entry.oldValue = static_cast<DWORD>(std::stoul(val.substr(p1 + 1, p2 - p1 - 1)));
                    entry.subKey = FromUtf8(val.substr(p2 + 1, p3 - p2 - 1));
                    entry.valueName = FromUtf8(val.substr(p3 + 1));
                    backup.regEntries.push_back(std::move(entry));
                }
            }
            catch (...)
            {
                continue;
            }
        }

        return backup.hasScheme || !backup.regEntries.empty();
    }

    // Collects all active xHCI controllers and their direct child USB Root Hub instance IDs.
    std::vector<std::wstring> CollectXhciAndRootHubIds(const std::vector<USBController>& controllers)
    {
        std::vector<std::wstring> ids;
        std::set<std::wstring> seen;

        auto addId = [&](const std::wstring& id) {
            if (!id.empty() && seen.insert(id).second)
                ids.push_back(id);
        };

        for (const auto& c : controllers)
        {
            addId(c.deviceId);

            DEVINST child = 0;
            if (CM_Get_Child(&child, c.devInst, 0) == CR_SUCCESS)
            {
                while (child != 0)
                {
                    wchar_t childId[MAX_DEVICE_ID_LEN] = {};
                    if (CM_Get_Device_IDW(child, childId, MAX_DEVICE_ID_LEN, 0) == CR_SUCCESS && childId[0])
                        addId(childId);

                    DEVINST sibling = 0;
                    if (CM_Get_Sibling(&sibling, child, 0) != CR_SUCCESS)
                        break;
                    child = sibling;
                }
            }
        }

        return ids;
    }

    void ApplyPowerOptimizations(const std::vector<USBController>& controllers)
    {
        PowerBackup backup;

        // 1. Active Windows power plan: PCIe Link State Power Management (Off) & USB Selective Suspend (Disabled).
        GUID* activeScheme = nullptr;
        if (PowerGetActiveScheme(nullptr, &activeScheme) == ERROR_SUCCESS && activeScheme)
        {
            backup.hasScheme = true;
            backup.schemeGuid = GuidToString(*activeScheme);

            DWORD val = 0;
            bool planChanged = false;

            if (PowerReadACValueIndex(nullptr, activeScheme, &GUID_SUBGROUP_PCIEXPRESS, &GUID_SETTING_PCIE_ASPM, &val) == ERROR_SUCCESS)
            {
                backup.hasPcieAc = true;
                backup.pcieAc = val;
            }
            if (PowerReadDCValueIndex(nullptr, activeScheme, &GUID_SUBGROUP_PCIEXPRESS, &GUID_SETTING_PCIE_ASPM, &val) == ERROR_SUCCESS)
            {
                backup.hasPcieDc = true;
                backup.pcieDc = val;
            }

            const bool pcieAcOk = PowerWriteACValueIndex(nullptr, activeScheme, &GUID_SUBGROUP_PCIEXPRESS, &GUID_SETTING_PCIE_ASPM, 0) == ERROR_SUCCESS;
            const bool pcieDcOk = PowerWriteDCValueIndex(nullptr, activeScheme, &GUID_SUBGROUP_PCIEXPRESS, &GUID_SETTING_PCIE_ASPM, 0) == ERROR_SUCCESS;
            if (pcieAcOk || pcieDcOk)
            {
                planChanged = true;
                PrintAccent("  [OK] ");
                std::cout << "Power plan: PCIe Link State Power Management set to Off.\n";
            }

            if (PowerReadACValueIndex(nullptr, activeScheme, &GUID_SUBGROUP_USB, &GUID_SETTING_USB_SELECTIVE_SUSPEND, &val) == ERROR_SUCCESS)
            {
                backup.hasUsbAc = true;
                backup.usbAc = val;
            }
            if (PowerReadDCValueIndex(nullptr, activeScheme, &GUID_SUBGROUP_USB, &GUID_SETTING_USB_SELECTIVE_SUSPEND, &val) == ERROR_SUCCESS)
            {
                backup.hasUsbDc = true;
                backup.usbDc = val;
            }

            const bool usbAcOk = PowerWriteACValueIndex(nullptr, activeScheme, &GUID_SUBGROUP_USB, &GUID_SETTING_USB_SELECTIVE_SUSPEND, 0) == ERROR_SUCCESS;
            const bool usbDcOk = PowerWriteDCValueIndex(nullptr, activeScheme, &GUID_SUBGROUP_USB, &GUID_SETTING_USB_SELECTIVE_SUSPEND, 0) == ERROR_SUCCESS;
            if (usbAcOk || usbDcOk)
            {
                planChanged = true;
                PrintAccent("  [OK] ");
                std::cout << "Power plan: USB Selective Suspend disabled.\n";
            }

            if (planChanged)
                PowerSetActiveScheme(nullptr, activeScheme);

            LocalFree(activeScheme);
        }

        // 2. Per-xHCI controller & USB Root Hub power saving keys.
        const std::vector<std::wstring> devIds = CollectXhciAndRootHubIds(controllers);
        size_t updatedDevices = 0;

        auto setTrackedDword = [&](const std::wstring& subKey, const wchar_t* valueName, DWORD newVal) -> bool {
            RegBackupEntry entry;
            entry.subKey = subKey;
            entry.valueName = valueName;
            entry.existed = ReadRegDword(subKey.c_str(), valueName, entry.oldValue);
            backup.regEntries.push_back(entry);
            return WriteRegDword(subKey.c_str(), valueName, newVal);
        };

        for (const auto& id : devIds)
        {
            const std::wstring devParams = L"SYSTEM\\CurrentControlSet\\Enum\\" + id + L"\\Device Parameters";
            const std::wstring wdfKey = devParams + L"\\WDF";
            const std::wstring d3ColdKey = devParams + L"\\e5b3b5ac-9725-4f78-963f-03dfb1d828c7";

            bool ok = false;
            ok |= setTrackedDword(wdfKey, L"IdleInWorkingState", 0);
            ok |= setTrackedDword(devParams, L"EnhancedPowerManagementEnabled", 0);
            ok |= setTrackedDword(devParams, L"AllowIdleIrpInD3", 0);
            ok |= setTrackedDword(devParams, L"SelectiveSuspendEnabled", 0);

            DWORD d3Val = 0;
            if (RegKeyExists(d3ColdKey.c_str()) && ReadRegDword(d3ColdKey.c_str(), L"D3ColdSupported", d3Val))
                ok |= setTrackedDword(d3ColdKey, L"D3ColdSupported", 0);

            if (ok)
                updatedDevices++;
        }

        if (updatedDevices > 0)
        {
            PrintAccent("  [OK] ");
            std::cout << "Disabled power saving on " << updatedDevices << " xHCI / USB Root Hub device(s).\n";
        }

        const std::filesystem::path backupPath = GetInstallDirectory() / ImodApp::POWER_BACKUP_FILE_NAME;
        WritePowerBackupFile(backupPath, backup);
    }

    void RestorePowerOptimizations()
    {
        const std::filesystem::path backupPath = GetInstallDirectory() / ImodApp::POWER_BACKUP_FILE_NAME;
        PowerBackup backup;

        if (!ReadPowerBackupFile(backupPath, backup))
        {
            PrintColored(Color::Muted, "  [INFO] ");
            std::cout << "No power-saving backup found to restore.\n";
            return;
        }

        if (backup.hasScheme)
        {
            GUID scheme = {};
            if (StringToGuid(backup.schemeGuid, scheme))
            {
                bool changed = false;
                if (backup.hasPcieAc)
                    changed |= (PowerWriteACValueIndex(nullptr, &scheme, &GUID_SUBGROUP_PCIEXPRESS, &GUID_SETTING_PCIE_ASPM, backup.pcieAc) == ERROR_SUCCESS);
                if (backup.hasPcieDc)
                    changed |= (PowerWriteDCValueIndex(nullptr, &scheme, &GUID_SUBGROUP_PCIEXPRESS, &GUID_SETTING_PCIE_ASPM, backup.pcieDc) == ERROR_SUCCESS);
                if (backup.hasUsbAc)
                    changed |= (PowerWriteACValueIndex(nullptr, &scheme, &GUID_SUBGROUP_USB, &GUID_SETTING_USB_SELECTIVE_SUSPEND, backup.usbAc) == ERROR_SUCCESS);
                if (backup.hasUsbDc)
                    changed |= (PowerWriteDCValueIndex(nullptr, &scheme, &GUID_SUBGROUP_USB, &GUID_SETTING_USB_SELECTIVE_SUSPEND, backup.usbDc) == ERROR_SUCCESS);

                if (changed)
                {
                    PowerSetActiveScheme(nullptr, &scheme);
                    PrintAccent("  [OK] ");
                    std::cout << "Restored power plan PCIe ASPM & USB Selective Suspend settings.\n";
                }
            }
        }

        size_t restoredKeys = 0;
        for (const auto& entry : backup.regEntries)
        {
            if (entry.existed)
            {
                if (WriteRegDword(entry.subKey.c_str(), entry.valueName.c_str(), entry.oldValue))
                    restoredKeys++;
            }
            else
            {
                if (DeleteRegValue(entry.subKey.c_str(), entry.valueName.c_str()))
                    restoredKeys++;
            }
        }

        if (restoredKeys > 0)
        {
            PrintAccent("  [OK] ");
            std::cout << "Restored " << restoredKeys << " xHCI / USB Root Hub power setting(s).\n";
        }
    }

    // Menu actions

    bool g_selfDeleteOnExit = false;
    std::filesystem::path g_selfDeleteExe;
    std::filesystem::path g_selfDeleteDir;

    void RunOptimize()
    {
        ClearConsole();
        std::cout << "\n";
        PrintAccent("  " + ToUtf8(APP_TITLE_W) + " - Optimize\n\n");

        const SecurityStatus sec = CheckWindowsSecurity();

        if (sec.isWin11_24H2OrNewer && (sec.hvciEnabled || sec.blocklistEnabled))
        {
            PrintColored(Color::Yellow, "  [WARN] ");
            std::cout << FormatWindowsVersion(sec) << " security settings will block xHCI access:\n";

            if (sec.hvciEnabled)
                std::cout << "    - Memory Integrity (HVCI) is enabled.\n";

            if (sec.blocklistEnabled)
            {
                std::cout << "    - Microsoft Vulnerable Driver Blocklist is enabled"
                          << (sec.blocklistInferredDefault ? " (default on 24H2+)." : ".") << "\n";
            }

            std::cout << "\n";

            if (!PromptYesNo("  Disable these settings now so " + ToUtf8(APP_TITLE_W) + " can run?"))
            {
                PrintColored(Color::Muted, "\n  Cancelled. No settings were modified.\n");
                return;
            }

            bool ok = true;

            if (sec.hvciEnabled)
            {
                if (WriteRegDword(HVCI_KEY, L"Enabled", 0))
                {
                    PrintAccent("  [OK] ");
                    std::cout << "Disabled Memory Integrity (HVCI).\n";
                }
                else
                {
                    PrintColored(Color::Red, "  [FAIL] ");
                    std::cout << "Could not disable Memory Integrity (HVCI).\n";
                    ok = false;
                }
            }

            if (sec.blocklistEnabled)
            {
                if (WriteRegDword(CI_CONFIG_KEY, L"VulnerableDriverBlocklistEnable", 0))
                {
                    PrintAccent("  [OK] ");
                    std::cout << "Disabled Microsoft Vulnerable Driver Blocklist.\n";
                }
                else
                {
                    PrintColored(Color::Red, "  [FAIL] ");
                    std::cout << "Could not disable Microsoft Vulnerable Driver Blocklist.\n";
                    ok = false;
                }
            }

            if (ok)
            {
                PrintColored(Color::Yellow, "\n  Reboot required.\n");
                std::cout << "  Restart your PC, then open " << ToUtf8(APP_TITLE_W) << " and select Optimize again.\n";
            }

            return;
        }

        PrintColored(Color::Muted, "  Disabling IMOD on all xHCI controllers...\n");
        const bool imodOk = DisableImodAllControllers(true, true);

        if (!imodOk)
        {
            PrintColored(Color::Red, "\n  [FAIL] ");
            std::cout << "Could not disable IMOD on all controllers. Startup task was not created.\n";
            return;
        }

        PrintColored(Color::Muted, "\n  Installing startup task...\n");

        std::filesystem::path installedExe;
        std::string copyError;

        if (!InstallSelfToProgramData(installedExe, copyError))
        {
            PrintColored(Color::Red, "  [FAIL] ");
            std::cout << copyError << "\n";
            return;
        }

        PrintAccent("  [OK] ");
        std::cout << "Installed to " << ToUtf8(installedExe.wstring()) << "\n";

        if (!RegisterScheduledTask(installedExe.wstring()))
        {
            PrintColored(Color::Red, "  [FAIL] ");
            std::cout << "Failed to create Task Scheduler entry \"" << ToUtf8(APP_TASK_NAME_W) << "\".\n";
            return;
        }

        PrintAccent("  [OK] ");
        std::cout << "Task Scheduler task configured.\n";

        PrintColored(Color::Muted, "\n  Disabling PCIe & xHCI USB power saving...\n");
        ApplyPowerOptimizations(FindUSBControllers());

        std::cout << "\n";
        PrintAccent("  Optimization complete.\n\n");
        PrintColored(Color::Yellow, "  Next step: ");
        std::cout << "keep this window open and run a speed test now.\n"
                  << "    - If results are similar or better, close this window and delete the downloaded .exe.\n"
                  << "    - If speeds dropped or you notice any issue, return to the menu and select 2 (Revert).\n";
    }

    void RunRevert()
    {
        ClearConsole();
        std::cout << "\n";
        PrintAccent("  " + ToUtf8(APP_TITLE_W) + " - Revert\n\n");

        if (DeleteScheduledTask())
        {
            PrintAccent("  [OK] ");
            std::cout << "Removed Task Scheduler task.\n";
        }
        else
        {
            PrintColored(Color::Muted, "  [INFO] ");
            std::cout << "Task Scheduler task was not present.\n";
        }

        PrintColored(Color::Muted, "\n  Restoring xHCI IMOD values...\n");
        RestoreImodAllControllers();

        PrintColored(Color::Muted, "\n  Restoring PCIe & xHCI USB power settings...\n");
        RestorePowerOptimizations();

        const std::filesystem::path installDir = GetInstallDirectory();
        std::error_code ec;

        if (std::filesystem::exists(installDir, ec))
        {
            if (IsRunningFromInstallDir())
            {
                std::filesystem::remove(installDir / ImodApp::BACKUP_FILE_NAME, ec);
                std::filesystem::remove(installDir / ImodApp::POWER_BACKUP_FILE_NAME, ec);
                std::filesystem::path exePath;

                if (GetExecutablePath(exePath))
                {
                    g_selfDeleteOnExit = true;
                    g_selfDeleteExe = exePath;
                    g_selfDeleteDir = installDir;
                }

                PrintAccent("\n  [OK] ");
                std::cout << "Scheduled cleanup of " << ToUtf8(installDir.wstring()) << " on exit.\n";
            }
            else
            {
                std::filesystem::remove_all(installDir, ec);

                if (!ec)
                {
                    PrintAccent("\n  [OK] ");
                    std::cout << "Removed " << ToUtf8(installDir.wstring()) << ".\n";
                }
                else
                {
                    PrintColored(Color::Yellow, "\n  [WARN] ");
                    std::cout << "Could not fully remove " << ToUtf8(installDir.wstring()) << ".\n";
                }
            }
        }
        else
        {
            PrintColored(Color::Muted, "\n  [INFO] ");
            std::cout << "Install folder was not present.\n";
        }

        PrintAccent("\n  Revert complete.\n");
    }

    void PrintStatusOverview()
    {
        const SecurityStatus sec = CheckWindowsSecurity();
        const bool taskInstalled = IsTaskInstalled();
        const std::vector<USBController> controllers = FindUSBControllers();
        const bool blockedOn24H2 = sec.isWin11_24H2OrNewer && (sec.hvciEnabled || sec.blocklistEnabled);

        std::string imodSummary = "Unavailable";
        bool imodDisabled = false;
        Color imodColor = Color::Muted;

        if (!controllers.empty() && !blockedOn24H2)
        {
            DriverRuntime runtime;
            std::string err;

            if (runtime.Load(err))
            {
                std::set<std::string> states;

                for (const auto& c : controllers)
                    states.insert(FormatImodState(runtime, c));

                if (states.size() == 1)
                {
                    imodSummary = *states.begin();
                    imodDisabled = (imodSummary == "Disabled (0x0)");
                    imodColor = Color::Yellow;
                }
                else
                {
                    imodSummary = "Mixed";
                    imodColor = Color::Yellow;
                }
            }
        }

        std::cout << "\n";
        PrintAccent("  " + ToUtf8(APP_TITLE_W) + "\n");
        PrintColored(Color::Muted, "  --------------------------------------\n\n");

        if (sec.buildNumber > 0)
        {
            PrintColored(Color::Muted, "  Windows   : ");
            PrintColored(Color::White, FormatWindowsVersion(sec) + "\n");
        }

        PrintColored(Color::Muted, "  xHCI IMOD : ");
        if (imodDisabled)
            PrintAccent(imodSummary);
        else
            PrintColored(imodColor, imodSummary);
        PrintColored(Color::Muted, " (" + std::to_string(controllers.size()) + " controller" +
            (controllers.size() == 1 ? "" : "s") + ")\n");

        PrintColored(Color::Muted, "  Startup   : ");
        if (taskInstalled)
            PrintAccent("Active (Task Scheduler)\n");
        else
            PrintColored(Color::Muted, "Not installed\n");

        if (blockedOn24H2)
        {
            PrintColored(Color::Muted, "  Security  : ");
            std::string msg;
            if (sec.hvciEnabled)
                msg += "HVCI";
            if (sec.hvciEnabled && sec.blocklistEnabled)
                msg += " + ";
            if (sec.blocklistEnabled)
                msg += "Driver Blocklist";
            PrintColored(Color::Red, msg + " active (will prompt on Optimize)\n");
        }

        std::cout << "\n";
    }

    // Reads a single menu choice (1, 2, 3) using virtual-key codes so top-row
    // 1/2/3 keys work on both QWERTY (1/2/3) and AZERTY (&/e/") without Shift.
    int ReadMenuChoice()
    {
        HANDLE hIn = GetStdHandle(STD_INPUT_HANDLE);
        DWORD mode = 0;

        if (hIn == INVALID_HANDLE_VALUE || !GetConsoleMode(hIn, &mode))
        {
            std::string line;
            if (!std::getline(std::cin, line))
                return 3;

            const size_t first = line.find_first_not_of(" \t\r\n");
            if (first == std::string::npos)
                return 0;

            const char c = line[first];
            if (c == '1') return 1;
            if (c == '2') return 2;
            if (c == '3') return 3;
            return 0;
        }

        FlushConsoleInputBuffer(hIn);

        while (true)
        {
            INPUT_RECORD rec = {};
            DWORD read = 0;

            if (!ReadConsoleInputW(hIn, &rec, 1, &read) || read == 0)
                return 3;

            if (rec.EventType != KEY_EVENT || !rec.Event.KeyEvent.bKeyDown)
                continue;

            const WORD vk = rec.Event.KeyEvent.wVirtualKeyCode;
            const wchar_t ch = rec.Event.KeyEvent.uChar.UnicodeChar;

            if (vk == '1' || vk == VK_NUMPAD1 || ch == L'1')
                return 1;
            if (vk == '2' || vk == VK_NUMPAD2 || ch == L'2')
                return 2;
            if (vk == '3' || vk == VK_NUMPAD3 || vk == VK_ESCAPE || ch == L'3')
                return 3;
        }
    }

    void RunMenu()
    {
        while (true)
        {
            ClearConsole();
            PrintStatusOverview();

            PrintAccent("  [1] "); std::cout << "Optimize\n";
            PrintColored(Color::Yellow, "  [2] "); std::cout << "Revert\n";
            PrintColored(Color::Muted,  "  [3] "); std::cout << "Exit\n\n";
            PrintAccent("  > ");
            std::cout << std::flush;

            const int choice = ReadMenuChoice();

            if (choice == 1)
            {
                RunOptimize();
                PauseReturn();
            }
            else if (choice == 2)
            {
                RunRevert();
                PauseReturn();
            }
            else if (choice == 3)
            {
                return;
            }
        }
    }

    void PrintHelp()
    {
        std::cout << ToUtf8(APP_TITLE_W) << "\n\n"
                  << "Usage:\n"
                  << "  " << ToUtf8(APP_EXE_NAME_W) << "            Launch interactive menu\n"
                  << "  " << ToUtf8(APP_EXE_NAME_W) << " --apply    Disable IMOD on all xHCI controllers silently\n"
                  << "  " << ToUtf8(APP_EXE_NAME_W) << " --help     Show this help message\n";
    }
}

int wmain(int argc, wchar_t* argv[])
{
    for (int i = 1; i < argc; i++)
    {
        if (_wcsicmp(argv[i], L"--help") == 0 || _wcsicmp(argv[i], L"-h") == 0 || _wcsicmp(argv[i], L"/?") == 0)
        {
            PrintHelp();
            return 0;
        }

        if (_wcsicmp(argv[i], L"--apply") == 0 || _wcsicmp(argv[i], L"--silent") == 0)
        {
            FreeConsole();
            return DisableImodAllControllers(false, false) ? 0 : 1;
        }
    }

    SetConsoleTitleW(APP_TITLE_W);
    const UINT originalCp = GetConsoleOutputCP();
    SetConsoleOutputCP(CP_UTF8);
    InitBrandColor();
    EnableVirtualTerminal();

    RunMenu();

    std::cout.flush();

    if (originalCp != 0)
        SetConsoleOutputCP(originalCp);

    if (g_selfDeleteOnExit)
        ScheduleSelfDelete(g_selfDeleteExe, g_selfDeleteDir);

    return 0;
}
