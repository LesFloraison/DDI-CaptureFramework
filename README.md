# renderduck_drv

**Zero-external-injection, hot-trigger D3D11 frame capture system** built on a **Thin UMD Proxy (`nvldumdx_proxy.dll`) + Official NVIDIA Driver + Pure Driver-Native D3D11 DDI Capture Engine (`ddi11_capture.dll`)** architecture, producing standard LZ4-compressed `'RDOC'` v1.2 / D3D11 v`0x14` `.rdc` files directly compatible with **RenderDuck (`riderduck` / `qriderduck` v1.44)**.

---

## Architecture Overview

1. **`nvldumdx_proxy.dll` (Ultra-Thin Passthrough Proxy)**
   - Compiled with static CRT (`/MT`), Control Flow Guard (`/guard:cf`), Loader-Lock-safe `DllMain`, depending only on `KERNEL32.dll` and `ADVAPI32.dll`.
   - Installed ONLY into **Slot `[2]` (D3D11)** of the NVIDIA dGPU's `UserModeDriverName` (`REG_MULTI_SZ`) registry entry — leaving DX9 (`[0]`), DX10 (`[1]`), DX12 (`[3]`), `nvlddmkm.sys` (Ring 0), and the official `DriverStore` completely untouched.
   - Locates and loads the untouched official DriverStore `nvldumdx.dll` via `nvldumdx_orig_path.txt` (with self-healing fallback to untouched Slot `[0]`).
   - Checks shared control plane (`Local\RdDrvSharedCtl_v1`) using read-only atomic volatile loads: non-target and OS-critical processes (`dwm.exe`, `explorer.exe`, `csrss.exe`, etc.) execute **zero-overhead raw passthrough** without ever loading `ddi11_capture.dll`.

2. **`ddi11_capture.dll` (Pure Driver-Native D3D11 WDDM 2.6 DDI Capture Engine)**
   - Depends ONLY on `KERNEL32.dll` (zero `d3d11.dll` / `dxgi.dll` / `vcruntime140.dll` imports, zero user-mode API hooking / Detours).
   - **Handle Transparency (`nvapi64.dll` safe)**: NEVER replaces NVIDIA `pDrvPrivate` pointers; all object metadata lives in concurrent side-maps keyed by raw `pDrvPrivate`, and NVAPI private queries (`>= 0x40000000`) are filtered cleanly.
   - **DDI Normalization**: Caps `pfnGetSupportedVersions` at `D3DWDDM2_6_DDI_SUPPORTED` and masks off `D3D11DDICAPS_COMMANDLISTS*` in `pfnGetCaps(D3D11DDICAPS_THREADING)` so `d3d11.dll` replays Deferred Contexts straight through the hooked Immediate Context DDI.
   - **DXBC Bytecode Recovery & InputLayout Resolution**: Safely recovers full original DXBC containers (`RDEF`/`ISGN`/`OSGN`/`SHEX`) via `VirtualQuery` + SEH backward scan (with synthetic DXBC + Microsoft DXBC MD5-variant digest fallback), and lazily resolves DDI `InputRegister` -> `(SemanticName, SemanticIndex)` from VS `ISGN`.
   - **Pure-DDI Initial-State Staging Readback**: Copy-on-First-Write during active capture plus CaptureEnd read-only resource readback using `hRTResource = NULL` staging resources with `pfnSetErrorCb` shielding — enabling true mid-run **hot-trigger capture** at arbitrary frames.
   - **MSHybrid / Optimus & Direct Display Present Detection**: Hooks `DXGI1_6_1_DDI_BASE_FUNCTIONS` (`Present`, `Present1`, `PresentMultiplaneOverlay*`, `Blt*`, `RotateResourceIdentities`), Windows 11 MSHybrid FlipEx cross-adapter `dxgi.dll` `ResourceCopy`/`ResourceCopyRegion` (`BIND_PRESENT` backbuffer -> opened cross-adapter scanout target), and MSHybrid Discard `Flush(0, D3D11_1DDI_FLUSH_UNLESS_NO_COMMANDS)` Present boundaries.
   - **Self-Contained `.rdc` Writer**: Emits standard RenderDoc/RenderDuck `'RDOC'` v1.2 / D3D11 `0x14` streams with 1 MiB double-buffered LZ4 streaming compression.

3. **`rd_ctl.exe` (Shared-Memory Control Plane & Global Hotkey Daemon)**
   - Manages `Local\RdDrvSharedCtl_v1` with permissive DACL + Low Integrity SACL so Low/Medium/High integrity processes can all communicate.
   - Supports **Whitelist mode** (default, safest), **Global Wildcard (`*`) mode** (auto-skipping critical OS & dev processes), **CLI hot-trigger** (`--pid`, `--exe`, `--all`), and **Global Hotkey (`F12`)**.

---

## Safety Mechanisms

- **Factory Registry Backup**: `scripts/backup_reg.ps1` backs up the exact NVIDIA `UserModeDriverName` to `backups/orig_umd.json` and `backups/orig_umd.reg`.
- **iGPU / MSHybrid Guard**: `scripts/enable_proxy.ps1` refuses to enable when no active non-NVIDIA iGPU is detected (unless `-AllowSingleGpu` is explicitly passed), protecting `dwm.exe`.
- **Boot-Time Failsafe Rollback**: `scripts/install_boot_rollback.ps1` registers a `SYSTEM` startup scheduled task (`RenderDuckDrv_BootRestoreUMD`) that automatically restores factory `UserModeDriverName` on every reboot.
- **Instant Toggle**: Both `scripts/enable_proxy.ps1` and `scripts/disable_proxy.ps1` cycle only the NVIDIA dGPU PnP device so `dxgkrnl.sys` refreshes `UserModeDriverName` immediately without rebooting or blinking the Intel iGPU desktop.

---

## Build Requirements

- Windows 11 x64 with Visual Studio 2022 (`v143`, CMake)
- Windows 11 SDK + WDK `10.0.26100` (`d3d10umddi.h`, `dxgiddi.h`)
- RenderDuck replay library (`RenderDuck\x64\Release\riderduck.lib` for `rdc_verify.exe`)

```powershell
cmake -S D:\AGYrepo\renderduck_drv -B D:\AGYrepo\renderduck_drv\build
cmake --build D:\AGYrepo\renderduck_drv\build --config Release
```

---

## Usage (Elevated PowerShell)

```powershell
# 1. Start the control plane daemon (Whitelist mode, or --mode wildcard)
.\build\Release\rd_ctl.exe daemon --mode whitelist --allow MyGame.exe --out .\captures

# 2. Enable D3D11 UMD Proxy (in another elevated terminal)
powershell -ExecutionPolicy Bypass -File .\scripts\enable_proxy.ps1

# 3. Launch your DX11 application normally (NO external injector!)
#    Then press F12 or trigger via CLI:
.\build\Release\rd_ctl.exe list
.\build\Release\rd_ctl.exe capture --exe MyGame.exe

# 4. ALWAYS restore factory NVIDIA UMD immediately after capturing:
powershell -ExecutionPolicy Bypass -File .\scripts\disable_proxy.ps1

# 5. Verify or inspect the captured .rdc in RenderDuck:
$env:PATH = "D:\AGYrepo\renderduck_drv\RenderDuck\x64\Release;$env:PATH"
.\build\Release\rdc_verify.exe .\captures\<file>.rdc --validate --save-png .\captures\frame.png
```
