# crosec-tcss (Craask / Alder Lake-N Fix)

Open-source Windows 11 **USB-C / TCSS MUX controller driver** (`ACPI\GOOG0014`) forked from [`isaiahscape/crosec-tcss`](https://github.com/isaiahscape/crosec-tcss) and fixed/live-verified on an **Acer Chromebook 314 (`CRAASNETO` / `Google_Craask` / `Nissa`, Intel Core i3-N305)** running **MrChromebox-2609.3 UEFI Full ROM** and **Windows 11 Pro 26H2 (Build 26300)**.

## Status (Live Verified)
- USB-C External SSD (both ports): **Working**
- USB-C Dock data transfer + charging: **Working**
- HDMI / DisplayPort Alt Mode external monitor output: **Working** (`rbuf0=0x00000314`)

## Root-Cause Fixes Over Upstream
1. **ChromeOS EC Host Command Protocol (`EC_LPC_ADDR_HOST_CMD`):** Write `0xDA` (`EC_COMMAND_PROTOCOL_3`) instead of `0x00`.
2. **Real PMC IPC Base & ACPI Path (verified from live `CRAASNETO` DSDT/SSDT):**
   - `PMC_IPC_OFFSET`: `0x2000` -> `0x0000` (real base `0xFE000000`, `INTC1026`).
   - `ACPI_PMC_PATH_PRIMARY`: `\_SB.PCI0.PMC.PMCU` -> `\_SB.PCI0.PMC_.MUX_`.
   - `PMC_IPC_POLL_INTERVAL_US`: `50` -> `50000` (prevents ~5-minute `KeDelayExecutionThread` hang) + `0xFFFFFFFF` fast-fail.
3. **Linux `intel_pmc_mux.c` OOB Message Format:**
   - `PMC_USBC_CMD = 0xA7`, `sub = 0`, 2-byte `CONNECT`/`DISCONNECT`/`SAFE_MODE`/`DP_HPD`.
   - Added 8-byte `PMC_ALTMODE_REQ` (`CrosTcss_SendPmcDpAltMode`) for DisplayPort Alt Mode (`PMC_USB_MODE_TYPE_DP = 1`).
4. **ChromeOS EC `USB_PD_MUX_*` Bitmasks (`cros_tcss_hw.h`):** Fixed to match `chromiumos/platform/ec/include/ec_commands.h`:
   - `USB_PD_MUX_HPD_IRQ = BIT(3) (0x08)`
   - `USB_PD_MUX_HPD_LVL = BIT(4) (0x10)`
   - `USB_PD_MUX_SAFE_MODE = BIT(5) (0x20)`
   - `USB_PD_MUX_TBT_COMPAT_ENABLED = BIT(6) (0x40)`
   - `USB_PD_MUX_USB4_ENABLED = BIT(7) (0x80)`
5. **Intel PMC `DP_HPD` Level Bit (`cros_tcss_hw.h`):** Fixed `PMC_USB_DP_HPD_LVL` from `BIT(6) (0x40)` to **`BIT(4) (0x10)`** to match `intel_pmc_mux.c` (sending `[14 10]` / `[14 30]` instead of `[14 40]` / `[14 60]`).
6. **EC Compatibility & Build Fixes:**
   - Cache & silence `EC_CMD_TYPEC_STATUS (0x0134)` after `EC_RES_INVALID_COMMAND` on `CRAASNETO`, falling back to `USB_PD_MUX_POLARITY_INVERTED` / `DFP`.
   - Fixed uninitialized `typecResp` warning (`C2220` under `/WX`).
   - Added `Dependencies = CrosEcBus` in `CrosTcssMux.inf`, CPUID `0xBE` (Alder Lake-N), and `ShuttingDown` abort flag.

## Requirements & Honest Safety Notes
- This is a **self-signed kernel-mode driver**. Windows **Test Mode** must stay enabled (`bcdedit /set testsigning on`) — which is also commonly required for custom ChromeOS audio drivers.
- Always create a Windows **System Restore Point** before installing or updating kernel drivers, and keep a fallback driver package (e.g., CoolStar `crosectypec.inf`) on hand.
- Because it targets `ACPI\GOOG0014` with `CRAASNETO`-verified ACPI offsets (`0xFE000000`), verify your board's `DSDT`/`SSDT` before using it on other Chromebook platforms.

## Build (GitHub Actions)
Push to `main` to build with `.github/workflows/build.yml` (`windows-2022` runner, `msbuild CrosTcssMux.vcxproj`, self-signed cert, `inf2cat`, `signtool`). Download the `CrosTcssMux-x64` artifact.

## Clean Installation (PowerShell as Administrator)
1. Extract the downloaded `CrosTcssMux-x64.zip` to a folder (for example, `C:\TCSS_Final`).
2. Import the test certificate (if not already trusted) and install cleanly into Windows `DriverStore`:
   ```powershell
   $inf = Get-ChildItem "C:\TCSS_Final" -Recurse -Filter "CrosTcssMux.inf" | Select-Object -First 1
   pnputil /add-driver "$($inf.FullName)" /install
   pnputil /restart-device "ACPI\GOOG0014\3&D928953&0"
   ```
3. Reboot normally and verify USB-C data, charging, and HDMI output.

## Credits
- Upstream driver: [`isaiahscape/crosec-tcss`](https://github.com/isaiahscape/crosec-tcss)
- Protocol references: [`chromiumos/platform/ec`](https://chromium.googlesource.com/chromiumos/platform/ec/) (`ec_commands.h`) and Linux `drivers/usb/typec/mux/intel_pmc_mux.c`
- UEFI firmware: [MrChromebox](https://mrchromebox.tech/)
