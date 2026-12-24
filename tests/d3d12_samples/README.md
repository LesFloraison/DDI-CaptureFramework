# D3D12 capture fixtures

All four programs present a 512 × 512 RGBA8 UNORM swap chain. Each sample prefers NVIDIA hardware, prints its adapter and PID, and accepts `--frames N` (1800 by default, 0 until Esc or close). `--hidden` keeps the window hidden.

| Executable | What the test exercises | What to look for |
| --- | --- | --- |
| `sample_d3d12_triangle` | DXBC shaders, an empty IA-enabled root signature and a POSITION/TEXCOORD vertex buffer | An interpolated triangle with a dark blue background |
| `sample_d3d12_advanced` | A compute queue generates indirect indexed draw arguments. The graphics queue waits for its fence and draws two foreground instances and a background quad with MRT and depth. | Orange and cyan foreground quads occlude the purple center. The left edge changes with updates to a persistently mapped VB. |
| `sample_d3d12_hot_trigger` | A copy queue uploads a texture, vertex buffer and constant buffer once before the first draw. Staging resources are released before rendering. | Trigger after frame 120 and inspect the red/green gradient on the quad. |
| `sample_d3d12_queues` | A copy queue swaps texture destinations on alternate frames. One pre-recorded list per backbuffer is submitted twice each frame. Between submissions the CPU waits for a fence, rewrites a mapped CB and replaces the SRV in the same descriptor slot. | Orange stays on the left, cyan on the right, with a dark gap between them. |

## Validate the source images

Build from the repository root with a Visual Studio developer shell. These commands use WARP for automated rendering and require no DCF driver or elevated privileges.

```powershell
cmake -S tests/d3d12_samples -B out/samples -G "Visual Studio 17 2022" -A x64
cmake --build out/samples --config Release
ctest --test-dir out/samples -C Release --output-on-failure
```

Use a hardware adapter for a separate source-image check. The optional `--debug` switch requires the Windows D3D12 debug layer.

```powershell
.\out\samples\Release\sample_d3d12_hot_trigger.exe --frames 125 --hidden --verify --debug
```

`--verify` copies the backbuffer to a readback heap before each Present. It compares selected pixels using [expected.h](expected.h), allowing two RGBA8 units per channel. The advanced sample also checks the second color attachment, depth and moving edge. Validation errors produce a nonzero exit code.

## Compare a replay

For actual capture, use the normal hardware path and omit `--debug`, `--verify` and `--warp` to keep the test workload free of validation copies. Allow the target in the controller and run the sample with `--frames 0`. Trigger a capture on the D3D12 process. After restoring the original driver settings, run the offline replay verifier with the matching scene name.

```powershell
rdc_verify.exe captured.rdc --expect-api D3D12 --sample hot_trigger --save-png replay.png
```

The scene names are `triangle`, `advanced`, `hot_trigger` and `queues`. A successful WARP test or source readback only confirms the sample output. The [simulated DDI test](../unit/test_ddi12_flow.cpp) also uses the triangle fixture and writes synthetic RDCs under `test_ddi12_flow_output`. Report those results separately from live DDI captures.
