# Stella IMOD Disabler

Standalone Windows x64 console tool that disables xHCI Interrupt Moderation (IMOD) across all detected USB xHCI host controllers to reduce USB3 interrupt latency, and persists the setting across reboots using Windows Task Scheduler.

## Why disable xHCI IMOD?

By default, Windows configures USB xHCI host controllers with an Interrupt Moderation interval of `0xC8` (50 us), batching USB interrupts instead of delivering them immediately. Setting `IMOD` to `0x0` removes that coalescing delay, which reduces round-trip latency on USB3 DMA bridges (FT601) and high-polling peripherals.

### Observed benchmark results

Measured on **100T DMA cards running STLA MITM** (results vary from PC to PC depending on CPU, motherboard, and USB controller topology):

- Intel laptop (PCH USB3, FT601): Lone Speed Test improved from ~9,500 reads/s (102 us) to **10,602 reads/s** (92 us); `mixed_24_cluster` improved by ~18% (4,448/s to 5,267/s).
- Desktop setups (Intel / AM5): gains up to **+2,500 reads/s** reported (e.g. 11,200/s to **13,800 reads/s** in Lone).
- Sequential throughput (MB/s) is mostly unchanged, as bulk transfers are already bandwidth-bound rather than interrupt-latency-bound.

### Platform notes

- Best results are typically seen on **Intel** and **AMD AM5** systems.
- Some **AMD AM4** platforms may see no gain or unstable behavior depending on motherboard/BIOS.
- Always run a speed test right after clicking **Optimize** while keeping the window open. If results drop or you notice any issue, select **2 (Revert)** immediately.

## Features

- Single standalone `.exe` (static CRT `/MT`, embedded UAC `requireAdministrator` manifest, embedded drivers, no external DLLs or files required).
- Minimal interactive console menu (supports top-row `1`/`2`/`3` on both QWERTY and AZERTY without Shift, plus Numpad `1`/`2`/`3` and `Esc`):
  1. **Optimize**:
     - On Windows 11 24H2 / 25H2+ (build 26100+), checks Memory Integrity (HVCI) and Microsoft Vulnerable Driver Blocklist and prompts to disable them if active (reboot required).
     - Backs up original IMOD register values to `%ProgramData%\StellaIMOD\imod_backup.json` and writes `0x0000` to all interrupters on every active xHCI controller with readback verification.
     - Disables **PCIe Link State Power Management (ASPM)** and **USB Selective Suspend** on the active Windows power plan (AC & DC), and disables per-device power saving (`IdleInWorkingState`, `EnhancedPowerManagementEnabled`, `AllowIdleIrpInD3`, `SelectiveSuspendEnabled`, and `D3ColdSupported` when present) on all xHCI controllers and their USB Root Hubs (backed up to `power_backup.json`).
     - Copies itself to `%ProgramData%\StellaIMOD\Stella IMOD Disabler.exe` and creates a Task Scheduler task (`Stella IMOD Disabler`) for Boot, Logon, and Wake from sleep (`--apply`), so you can safely delete the downloaded `.exe`.
  2. **Revert**:
     - Deletes the Task Scheduler task.
     - Restores the saved original IMOD values (or Windows default `0xC8` / 50 us) with readback verification.
     - Restores the original Windows power plan and per-device xHCI / USB Root Hub power settings from backup.
     - Removes `%ProgramData%\StellaIMOD`.
  3. **Exit**: closes the console.
- Task Scheduler only (no Registry Run entries).

## Usage

Download `Stella IMOD Disabler.exe` from [Releases](../../releases) and run it as Administrator.

Command-line flags:

```text
Stella IMOD Disabler.exe --apply   Disable IMOD on all xHCI controllers silently
Stella IMOD Disabler.exe --help    Show usage information
```

## Building from source

Requires Visual Studio 2022 (or newer) C++ Build Tools for x64.

```cmd
build.cmd
```

Output: `dist\Stella IMOD Disabler.exe`.

### Custom branding

Brand name and accent color are controlled centrally via `src/brand.h` and environment variables (`BRAND_NAME`, default `Stella`; `BRAND_COLOR`, 6-digit hex RGB, default `FF96C8`):

```cmd
set BRAND_NAME=MyBrand
set BRAND_COLOR=55CCFF
build.cmd
```

This builds `dist\MyBrand IMOD Disabler.exe` with matching title, Task Scheduler task name, `%ProgramData%\MyBrandIMOD` install folder, and `#55CCFF` console accent color.

## Credits

Made by @htdf
