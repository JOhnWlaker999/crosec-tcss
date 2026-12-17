# CrosTcssMux v3.3.0 (Final) — Acer Chromebook 314 (`CRAASNETO` / `Nissa`)

Open-source Windows 11 KMDF driver bridging the **ChromeOS Embedded Controller (`EC`)** to the **Intel PMC North Mux-Agent (`INTC1026`, `0xFE000000`)** for full **USB-C 3.0 data, charging docks, and HDMI Alt Mode** on **Acer Chromebook 314 (`CRAASNETO` / `i3-N305`)**.

## Verified Features
- Both USB-C ports support **USB 3.0**, **charging docks**, and **DisplayPort/HDMI Alt Mode** simultaneously.
- Matches real `CRAASNETO` `DSDT`/`SSDT` tables (`0xFE000000`, `\_SB.PCI0.PMC_.MUX_`) and Linux `intel_pmc_mux.c` / ChromeOS `ec_commands.h`.
- Built and signed automatically via **GitHub Actions** (`windows-2022`).

## What Changed in v3.3.0 (Final Stability Release)
1. **EC LPC Collision Auto-Retry (`cros_tcss_transport.c`)**: Retries up to 3 times with backoff (`10 ms`, `30 ms`) when colliding with `crosec.sys` or `ACPI.sys` (`result == Command` echo such as `282 = 0x011A`, `BUSY`, `IN_PROGRESS`, torn header, or checksum mismatch).
2. **Reduced EC Contention (`cros_tcss_hw.h`, `cros_tcss_irq.c`, `CrosTcssMux.c`)**: Removed redundant `GET_NEXT_EVENT (0x0067)` and `HOST_EVENT_GET_B (0x0087)` polling, increased watchdog period from `500 ms` to `1000 ms`, raised EC poll interval to `2 ms`, and tightened EC timeout to `1.5 s` to reduce `ACPI Event ID 13`.
3. **Disconnect Debounce (`cros_tcss_irq.c`)**: Requires 2 consecutive retry confirmations (`250 ms` apart = `500 ms`) of `USB_PD_MUX_NONE (0x00)` before sending `PMC_USB_DISCONNECT`, preventing transient EC glitches from dropping active docks/HDMI.
4. **Automatic PMC Retry (`cros_tcss_irq.c`)**: Keeps `PmcConfigured = FALSE` and restores `oldMuxState` on failed `DP_ALT_MODE`, `CONNECT`, or `DP_HPD` calls so the next tick retries cleanly.
5. **Clean Resume Settle (`CrosTcssMux.c`)**: Gives the EC `150 ms` (up from `50 ms`) to stabilize after boot / Modern Standby / Hibernate resume before reprogramming the PMC crossbar.

## Installation
1. Build via GitHub Actions and download `CrosTcssMux-x64`.
2. Ensure `Test Mode` is enabled (`bcdedit /set testsigning on`) and Secure Boot is off.
3. Install cleanly into Windows DriverStore:
   ```cmd
   pnputil /add-driver CrosTcssMux.inf /install
   ```
4. Restart the laptop.

## Credits
Forked from `isaiahscape/crosec-tcss` and fixed/hardened for `CRAASNETO` (`i3-N305`, `MrChromebox-2609.3`, Windows 11 Pro 26H2).
