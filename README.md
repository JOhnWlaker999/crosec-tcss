# crosec-tcss — Acer Chromebook 314 (`CRAASNETO` / `Google_Craask`) Windows 11 Fix

Fixed, test-signed, open-source Windows 11 **USB-C / TCSS MUX controller driver** (`ACPI\GOOG0014`) forked from [`isaiahscape/crosec-tcss`](https://github.com/isaiahscape/crosec-tcss).

> **Download ready-to-install build:** Grab `CrosTcssMux-x64.zip` from the [**Releases**](https://github.com/JOhnWlaker999/crosec-tcss/releases) page.

## Tested Hardware & OS
| Component | Details |
| :--- | :--- |
| Laptop | Acer Chromebook 314 (`CRAASNETO` / `Google_Craask` / `Nissa`) |
| CPU | Intel Core i3-N305 (Alder Lake-N, CPUID `0xBE`) |
| Firmware | MrChromebox-2609.3 UEFI Full ROM |
| OS | Windows 11 Pro 26H2 (Build 26300) |

## Live-Verified Status
| Feature | Status |
| :--- | :--- |
| USB-C External SSD (both ports) | Working |
| USB-C Dock data transfer | Working |
| USB-C Charging / PD pass-through | Working |
| HDMI / DisplayPort Alt Mode monitor output | Working (`rbuf0=0x00000314`) |

## What Was Fixed (6 Root-Cause Bugs)
1. **EC Host Command Protocol (`EC_LPC_ADDR_HOST_CMD`):** Changed `0x00` → `0xDA` (`EC_COMMAND_PROTOCOL_3`).
2. **Real `CRAASNETO` PMC IPC Base & ACPI Path (from live DSDT/SSDT):**
   - `PMC_IPC_OFFSET`: `0x2000` → `0x0000` (real base `0xFE000000`, `INTC1026`).
   - `ACPI_PMC_PATH_PRIMARY`: `\_SB.PCI0.PMC.PMCU` → `\_SB.PCI0.PMC_.MUX_`.
   - `PMC_IPC_POLL_INTERVAL_US`: `50` → `50000` (fixes ~5-minute `KeDelayExecutionThread` hang) + `0xFFFFFFFF` fast-fail.
3. **Linux `intel_pmc_mux.c` OOB Format:**
   - `PMC_USBC_CMD = 0xA7`, `sub = 0`, 2-byte `CONNECT` / `DISCONNECT` / `SAFE_MODE` / `DP_HPD`.
   - Added 8-byte `PMC_ALTMODE_REQ` (`CrosTcss_SendPmcDpAltMode`) for DisplayPort Alt Mode (`PMC_USB_MODE_TYPE_DP = 1`).
4. **ChromeOS EC `USB_PD_MUX_*` Bitmasks (`cros_tcss_hw.h`):** Fixed to match [`ec_commands.h`](https://chromium.googlesource.com/chromiumos/platform/ec/+/master/include/ec_commands.h):
   - `USB_PD_MUX_HPD_IRQ = BIT(3) (0x08)`
   - `USB_PD_MUX_HPD_LVL = BIT(4) (0x10)`
   - `USB_PD_MUX_SAFE_MODE = BIT(5) (0x20)`
   - `USB_PD_MUX_TBT_COMPAT_ENABLED = BIT(6) (0x40)`
   - `USB_PD_MUX_USB4_ENABLED = BIT(7) (0x80)`
5. **Intel PMC `DP_HPD` Level Bit (`cros_tcss_hw.h`):** Fixed `PMC_USB_DP_HPD_LVL` from `BIT(6) (0x40)` → **`BIT(4) (0x10)`** to match `intel_pmc_mux.c` (sends `[14 10]` / `[14 30]` instead of `[14 40]` / `[14 60]`).
6. **EC Compatibility & Stability:**
   - Cached & silenced unsupported `EC_CMD_TYPEC_STATUS (0x0134)` on `CRAASNETO` with clean `MUX_INFO` fallback.
   - Fixed uninitialized `typecResp` warning (`C2220` under `/WX`).
   - Added `Dependencies = CrosEcBus` in `CrosTcssMux.inf`, CPUID `0xBE`, and `ShuttingDown` abort flag.

## Requirements & Safety Notes
- **Self-signed kernel driver:** Windows **Test Mode** must be enabled (`bcdedit /set testsigning on`).
- Always create a **System Restore Point** before installing kernel drivers and keep a fallback driver (e.g., CoolStar `crosectypec.inf`).
- PMC base `0xFE000000` was verified on `CRAASNETO`; check your board's DSDT/SSDT before installing on other Chromebooks.

## Installation (PowerShell as Administrator)
1. Download `CrosTcssMux-x64.zip` from [**Releases**](https://github.com/JOhnWlaker999/crosec-tcss/releases) and extract it to `C:\TCSS_Final`.
2. Run:
   ```powershell
   \$inf = Get-ChildItem "C:\TCSS_Final" -Recurse -Filter "CrosTcssMux.inf" | Select-Object -First 1
   pnputil /add-driver "$($inf.FullName)" /install
   pnputil /restart-device "ACPI\GOOG0014\3&D928953&0"
