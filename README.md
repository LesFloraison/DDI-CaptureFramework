# DDI-CaptureFramework

**Zero-extra-DLL, hot-trigger D3D11 frame capture framework (`DCF`, Scheme A+)** built on a **Single Fused Drop-In `nvldumdx.dll` (Direct `nvwgf2umx.dll` Loader + Static Driver-Native DDI11 Capture) + Out-of-Process Shared-Memory Ring Offload (`dcf_ctl.exe`)**, producing standard LZ4-compressed `'RDOC'` v1.2 / D3D11 v`0x14` `.rdc` files directly compatible with **RenderDoc (`renderdoc` / `qrenderdoc`)**.

---

## Architecture Overview (Scheme A+)

1. **`nvldumdx.dll` (Single Fused Drop-In UMD — Zero Extra DLLs in Target Process)**
   - Compiled with static CRT (`/MT`), Control Flow Guard (`/guard:cf`), Loader-Lock-safe `DllMain`, depending **only** on `KERNEL32.dll` and `ADVAPI32.dll` (zero `d3d11.dll`, `dxgi.dll`, `vcruntime140.dll`, `lz4`, or `.rdc` disk write I/O).
   - Installed ONLY into **Slot `[2]` (D3D11)** of the NVIDIA dGPU's `UserModeDriverName` (`REG_MULTI_SZ`) registry entry — leaving DX9 (`[0]`), DX10 (`[1]`), DX12 (`[3]`), `nvlddmkm.sys` (Ring 0), and the official `DriverStore` completely untouched.
   - Bypasses DriverStore's `nvldumdx.dll` and directly loads official signed **`nvwgf2umx.dll`** (and `nvd3dumx.dll` on demand) from the DriverStore directory via `nvldumdx_orig_path.txt` (with self-healing fallback to untouched Slot `[0]`).
   - Target D3D11 processes contain **zero extra DLLs** — only `nvldumdx.dll` + official signed `nvwgf2umx.dll`, matching the exact module names and count of a stock NVIDIA driver installation.
   - Checks shared control plane (`Local\DcfSharedCtl_v1`) using read-only atomic volatile loads: non-target and OS-critical processes (`dwm.exe`, `explorer.exe`, `csrss.exe`, etc.) execute **zero-overhead raw passthrough**.
   - **Pure Driver-Native D3D11 WDDM 2.6 DDI Capture Engine (Statically Linked)**:
     - Handle transparency (`nvapi64.dll` safe), WDDM 2.6 DDI normalization + Deferred Context replay, DXBC recovery + VS `ISGN` InputLayout resolution, Copy-on-First-Write & CaptureEnd initial-state readback, MSHybrid FlipEx / Direct Display Present detection.
     - Streams aligned D3D11 capture chunks incrementally into `Local\DcfDataRing_v1` (32 MiB shared-memory circular ring) without holding monolithic capture buffers or running LZ4 / file writes inside the target process.

2. **`dcf_ctl.exe` (Control Plane, Global Hotkey Daemon & Out-of-Process LZ4/RDC Sink)**
   - Manages `Local\DcfSharedCtl_v1` and `Local\DcfDataRing_v1` (with permissive DACL + Low Integrity SACL).
   - Background `CaptureRingSink` thread drains streamed D3D11 chunks from the 32 MiB shared-memory ring, performs 1 MiB double-buffered LZ4 streaming compression, and writes `'RDOC'` v1.2 / D3D11 `0x14` `.rdc` files out-of-process.
   - Supports **Whitelist mode** (default, safest), **Global Wildcard (`*`) mode**, **CLI hot-trigger** (`--pid`, `--exe`, `--all`), and **Global Hotkey (`F12`)**.

---

## Safety Mechanisms

- **Factory Registry Backup**: `scripts/backup_reg.ps1` backs up the exact NVIDIA `UserModeDriverName` to `backups/orig_umd.json` and `backups/orig_umd.reg`.
- **iGPU / MSHybrid Guard**: `scripts/enable_proxy.ps1` refuses to enable when no active non-NVIDIA iGPU is detected (unless `-AllowSingleGpu` is explicitly passed), protecting `dwm.exe`.
- **Boot-Time Failsafe Rollback**: `scripts/install_boot_rollback.ps1` registers a `SYSTEM` startup scheduled task (`DCF_BootRestoreUMD`) that automatically restores factory `UserModeDriverName` on every reboot.
- **Instant Toggle**: Both `scripts/enable_proxy.ps1` and `scripts/disable_proxy.ps1` cycle only the NVIDIA dGPU PnP device so `dxgkrnl.sys` refreshes `UserModeDriverName` immediately without rebooting or blinking the Intel iGPU desktop.

---

## Build Requirements

- Windows 11 x64 with Visual Studio 2022 (`v143`, CMake)
- Windows 11 SDK + WDK (`d3d10umddi.h`, `dxgiddi.h`; auto-detected or pass `-DWDK_INCLUDE_DIR=...`)
- *(Optional)* RenderDoc replay SDK (`-DRENDERDOC_REPLAY_DIR=<path>` containing `renderdoc_replay.h` and `renderdoc.lib`, only needed to build the optional `rdc_verify.exe` offline replay verifier; `DDI-CaptureFramework` itself has zero dependency on RenderDoc)

```powershell
cmake -S . -B .\build
cmake --build .\build --config Release
```

---

## Usage

### Option 1: Universal GUI Launcher (`dcf_launcher.exe`, Recommended)

Run `.\build\Release\dcf_launcher.exe` (UAC administrator elevation built into manifest):
- Displays a live **Capture Readiness Banner** (`READY` / `WAITING` / `CAPTURING` / `NOT READY`), active iGPU/dGPU/Slot `[2]` status, backup status, and `DCF_BootRestoreUMD` task status.
- Hosts `Local\DcfSharedCtl_v1` and the 32 MiB `Local\DcfDataRing_v1` sink internally (no separate `dcf_ctl daemon` window required).
- Manages target presets (`dcf_launcher_presets.ini`), launches targets (auto-enabling Slot `[2]` and temporary MSHybrid NVIDIA preference if enabled), shows live attached DX11 processes & FPS, performs live **0-Extra-DLL module audits**, and runs optional `rdc_verify.exe --validate` or opens `.rdc` files directly in RenderDoc (`qrenderdoc.exe`).
- Automatically restores factory NVIDIA `UserModeDriverName` and temporary `UserGpuPreferences` on exit.

### Option 2: CLI (Elevated PowerShell)

```powershell
# 1. Start the control plane + ring sink daemon (Whitelist mode, or --mode wildcard)
.\build\Release\dcf_ctl.exe daemon --mode whitelist --allow MyGame.exe --out .\captures

# 2. Enable D3D11 UMD (Slot[2] -> build\Release\nvldumdx.dll)
powershell -ExecutionPolicy Bypass -File .\scripts\enable_proxy.ps1

# 3. Launch your DX11 application normally (NO external injector, ZERO extra DLLs!)
#    Then press F12 or trigger via CLI:
.\build\Release\dcf_ctl.exe list
.\build\Release\dcf_ctl.exe capture --exe MyGame.exe

# 4. ALWAYS restore factory NVIDIA UMD immediately after capturing:
powershell -ExecutionPolicy Bypass -File .\scripts\disable_proxy.ps1

# 5. Open the captured .rdc directly in RenderDoc (qrenderdoc.exe),
#    or optionally run offline GPU replay verification if rdc_verify.exe was built:
$env:PATH = "C:\Program Files\RenderDoc;$env:PATH"
.\build\Release\rdc_verify.exe .\captures\<file>.rdc --validate --save-png .\captures\frame.png
```
