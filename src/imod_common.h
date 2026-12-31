#pragma once

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <cstdint>
#include "brand.h"

namespace ImodApp
{
    constexpr const wchar_t* APP_VERSION = L"1.1";
    constexpr const wchar_t* BACKUP_FILE_NAME = L"imod_backup.json";
    constexpr const wchar_t* POWER_BACKUP_FILE_NAME = L"power_backup.json";

    // IMOD interval values, in 250 ns units.
    constexpr uint32_t IMOD_DISABLED = 0x0000;
    constexpr uint32_t IMOD_WINDOWS_DEFAULT = 0x00C8; // 50 us

    // Bits 15:0 hold the interval (IMODI); bits 31:16 hold the live counter (IMODC).
    constexpr uint32_t IMOD_INTERVAL_MASK = 0x0000FFFF;

    // PCI configuration space offsets and constants.
    constexpr DWORD PCI_REG_VENDOR_DEVICE = 0x00;
    constexpr DWORD PCI_REG_COMMAND = 0x04;
    constexpr DWORD PCI_REG_CLASS_CODE = 0x08;
    constexpr DWORD PCI_REG_BAR0 = 0x10;
    constexpr DWORD PCI_REG_BAR1 = 0x14;
    constexpr DWORD PCI_COMMAND_MEMORY_SPACE = 0x0002;
    constexpr DWORD PCI_CLASS_XHCI = 0x0C0330;

    // xHCI capability and runtime register offsets.
    constexpr uint32_t CAPABILITY_WINDOW_SIZE = 0x1000;
    constexpr uint32_t HCSPARAMS1_OFFSET = 0x04;
    constexpr uint32_t RTSOFF_OFFSET = 0x18;
    constexpr uint32_t INTERRUPTER_OFFSET = 0x20;
    constexpr uint32_t INTERRUPTER_SIZE = 0x20;
    constexpr uint32_t IMOD_OFFSET = 0x04;
    constexpr uint32_t MAX_INTERRUPTERS = 1024;

    // WinRing0x64.dll exports.
    using InitializeOls_t = BOOL(WINAPI*)();
    using DeinitializeOls_t = VOID(WINAPI*)();
    using ReadPciConfigDwordEx_t = BOOL(WINAPI*)(DWORD pciAddress, DWORD regAddress, PDWORD value);

    // inpoutx64.dll exports.
    using MapPhysToLin_t = PBYTE(WINAPI*)(PBYTE physicalAddress, DWORD size, HANDLE* physicalMemoryHandle);
    using UnmapPhysicalMemory_t = BOOL(WINAPI*)(HANDLE physicalMemoryHandle, PBYTE linearAddress);
    using IsInpOutDriverOpen_t = BOOL(WINAPI*)();
}
