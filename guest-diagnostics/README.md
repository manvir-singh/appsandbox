# App Sandbox guest diagnostics

These two portable x64 Windows tools check for changes to private RAM and exercise Direct3D 12 without installing a game. They need no administrator privileges, network access, assets or additional runtimes.

## Streaming test for the 16 GiB GPU

1. Extract the full archive in a writable local folder **inside the Windows guest**. Save work first because an unstable guest can reset. Leave the three VM memory optimizations disabled.
2. Launch **RunStreaming.cmd** once. It starts both programs. Use Alt+Tab to confirm MemoryWatch shows **READY** and GpuLoad shows the intended **SELECTED** adapter and **STREAM_PROGRESS**. Leave the animation visible.
3. GpuLoad runs for 60 minutes after initialization. MemoryWatch runs independently for 65 minutes. Both stop automatically. The consoles wait for a key so you can read the results. To end early, press Esc in the animation and Ctrl+C in the MemoryWatch console.
4. Keep both files from **logs**, especially after a reset. If one program fails, stop the other and preserve both logs before repeating.

| Component | Streaming launcher settings |
| --- | --- |
| GpuLoad graphics | 3840 x 2160, borderless fullscreen, independent direct queue |
| GpuLoad RAM | 4096 MiB of cycling source data plus 192 MiB of upload and readback staging |
| GpuLoad GPU buffers | 10240 MiB in 640 committed 16 MiB buffers. Windows manages actual VRAM residency. |
| MemoryWatch | A separate 4096 MiB read-only region, 100 ms pause between checks |

Allow additional memory for Windows, rendering and the driver. Run only one launcher at a time. Monitor **free_ram_MiB**, **commit_headroom_MiB** and **local_MiB**. If the guest is low on memory, reduce **--ram-mib** or the MemoryWatch size.

To run the same test manually, use two guest PowerShell windows in the extracted directory.

~~~powershell
.\MemoryWatch.exe --mib 4096 --seconds 3900 --pause-ms 100
~~~

~~~powershell
.\GpuLoad.exe --mode stream --width 3840 --height 2160 --ram-mib 4096 --vram-mib 10240 --seconds 3600
~~~

For a short setup check, run GpuLoad alone with **--seconds 30 --ram-mib 256 --vram-mib 512** in place of the corresponding values. For a controlled comparison, repeat the full streaming test with **--steady** appended to the GpuLoad command. Transfers, verification, rendering and all four queues continue with fixed RAM, GPU buffers and graphics pipeline.

### What streaming checks

The CPU fills 16 MiB source blocks with deterministic patterns. A worker submits batches of three transfers with up to six in flight. Each upload uses a copy queue. A compute queue transforms every word in place. A second copy queue downloads the entire result. GPU fences order these stages for each block. Other blocks and the separate graphics queue can run concurrently. Actual overlap depends on GPU-PV, the driver and the GPU.

After the download fence completes, the CPU checks all 4,194,304 words against the original seed and transfer number. It releases and replaces the source allocation after checking it. Starting on the second sweep of GPU buffers, it releases and replaces each GPU allocation just before uploading to it again. The test drains pending transfers on normal exit. A timed run must cover both pools and, with recycling enabled, start reuse before it can pass.

**STREAM_PROGRESS** records submitted and checked transfer counts, fence values for each stage and RAM and GPU replacement counts. **roundtrip_MiB** counts each verified payload once. The same number of MiB went in each direction. **gpu_replacements** stays at zero during the first sweep. On a clean finish, submitted, checked and all three fences should match. Streaming tests immediate round trips. The mixed workload below checks whether data stayed intact between visits to a GPU buffer.

In stream mode, **--ram-mib** accepts 96 to 8192 MiB and defaults to 4096. **--vram-mib** accepts 96 to 16384 MiB and defaults to 512. Both sizes must be multiples of 16. The launcher supplies the larger GPU size explicitly.

## Original mixed workload

1. Extract the entire archive into a writable local folder in a trusted Windows guest. Use the freshly built tools. Keep the untrusted guest disk offline for a clean comparison.
2. Save your work. The GPU test is intentionally demanding and an unstable VM could reset.
3. Double-click **RunBoth.cmd**. Check that MemoryWatch reports **READY**, and that GpuLoad marks your intended GPU **SELECTED**. Leave the animation visible for the display test.
4. MemoryWatch checks 1 GiB for 65 minutes with a 100 ms pause between scans. GpuLoad runs for 60 minutes at 3840 x 2160 with 10 GiB of compute buffers, leaving five minutes to look for delayed errors. The programs run independently. Stop the GPU with Esc in the animation window. Press Ctrl+C in each console to stop both early.
5. Keep both files from **logs**. If either tool reports a failure, stop the other one and save the logs before repeating. After a reset, copy the logs before changing any settings.

The launcher writes logs beside the tools. When running an executable from a terminal, logs go into the current directory's logs folder. Both tools use UTC timestamps, elapsed milliseconds and a unique file per process. They flush every record to disk. A sudden reset can still lose the last record.

## Compare workloads

Start in PowerShell in the extracted folder. Keep the VM's three memory optimizations disabled and hold its RAM, CPU count and driver version constant. Use one GPU command per run, with MemoryWatch running in a separate console.

| Run | Command | What it exercises |
| --- | --- | --- |
| Baseline | `.\MemoryWatch.exe --mib 1024 --seconds 3900 --pause-ms 100` | Private guest memory with the GPU program closed |
| Adapter inventory | `.\GpuLoad.exe --list` | D3D12 hardware adapter indexes, names, local identifiers and driver versions |
| Compute | `.\GpuLoad.exe --mode compute --vram-mib 10240` | Uploads, GPU writes, repeated full buffer checks and CPU readback without a swap chain |
| Rendering | `.\GpuLoad.exe --mode render --width 3840 --height 2160` | Graphics pipelines, a moving scene and window presentation without the compute buffers |
| Mixed | `.\GpuLoad.exe --width 3840 --height 2160 --vram-mib 10240` | Both paths together, as in the launcher |
| Mixed, fixed resources | `.\GpuLoad.exe --width 3840 --height 2160 --vram-mib 10240 --steady` | Mixed load without periodic pipeline creation or buffer replacement |
| Lower memory | `.\GpuLoad.exe --width 3840 --height 2160 --vram-mib 2048` | Same 4K render workload with 2 GiB of buffers |

Use **--adapter 1** or another index from **--list** to select a different GPU. Index 0 is the first Direct3D 12 hardware adapter in DXGI high-performance order. The load test never silently falls back to a software adapter. Use **--vsync** for synchronized presentation.

Mixed, stream and render modes open in borderless fullscreen on the primary guest display. The image scales to fit the display as its size changes. The requested render resolution stays fixed. Press **Alt+Tab** to check the consoles or **Esc** in the animation to stop GpuLoad. Compute mode runs without a graphics window.

GpuLoad accepts buffer requests in multiples of 16 MiB up to 16384 MiB. Both launchers request 10240 MiB across 640 buffers. Running GpuLoad without arguments still uses 512 MiB at 1920 x 1080. Look for **ALLOCATED buffer_MiB=10240** to confirm allocation. In the mixed launcher, the first 640 frames populate the buffers before the full-block verification count starts increasing. **local_MiB** shows current local usage and the budget reported by DXGI when available. Windows controls residency, and rendering and driver allocations can affect total VRAM use.

If the mixed run fails, repeat with the same settings and change one variable at a time. For example, compare the same guest workload with host hardware-accelerated GPU scheduling on and off, rebooting the host between settings. For an independent baseline, run MemoryWatch alone with GPU-PV disabled. A successful run does not rule out intermittent faults.

## Read the results

| Record | Interpretation |
| --- | --- |
| CORRUPTION PAGE_START_ONE | The first 32-bit word of a 4 KiB page changed to 1. The initial pattern never uses that value. |
| CORRUPTION WORD_MISMATCH | Another unexpected change in the monitor's private memory. Examine the byte offset, expected value, actual value and immediate reread. |
| FAIL GPU_COMPARE | A previously written GPU buffer differed from its expected contents when revisited. |
| FAIL CPU_READBACK | A copied sample of the latest GPU output differed from the CPU reference. |
| FAIL STREAM_SOURCE | A returned word failed verification and the original source word in RAM also differed when reread. |
| FAIL STREAM_READBACK | A returned word failed verification while the original source word matched on reread. The transfer, compute or readback path may be involved. |
| ERROR | Setup, API, allocation, shader compilation or synchronization failed. Check the failing call, HRESULT, device removal reason and memory budgets. |
| PASS / STOPPED | Completed without a detected error, or stopped early. An abrupt end without either record is inconclusive. |

Exit codes are **0** for success, **1** for setup or runtime error, **2** for a real data mismatch and **3** for an interrupted run. Preserve the selected GPU, settings and both logs along with any Windows stop code. A mismatch establishes a symptom. It cannot by itself identify which software or hardware wrote the data.

## How the checks work

MemoryWatch allocates private, pageable memory, fills each word with an address-dependent pattern, and protects the region as read-only. It checks every page start first and then all remaining words. It stops after the first bad sweep, with a maximum of 16 reports. It never writes into another process. Use **--mib** to select 1 through 8192 MiB and **--pause-ms** to change the 250 ms pause between sweeps. A transient change that disappears between reads can escape detection.

In mixed mode GpuLoad uses a D3D12 direct queue, a procedural pixel shader, and a compute shader. Each compute frame processes one 16 MiB block. Before reusing it, the GPU compares every word with its previous deterministic pattern. A rotating 4 KiB page of new output is checked independently on the CPU after the fence completes. By default, approximately every two seconds the tool creates another graphics pipeline variant and recycles a GPU allocation when multiple blocks are available. A new allocation must be filled before it can be checked. The verified MiB counter is cumulative and stays at zero in render-only mode. No comparison is made against the displayed image in a normal run.

Both programs accept **--seconds** from 1 to 86400 and default to one hour when run directly. Run **--help** for options. The GPU workload exercises selected graphics operations and does not reproduce any particular game's engine or memory usage.

## Quick self-tests

Run these separately from an actual diagnostic session.

```powershell
.\MemoryWatch.exe --self-test
.\GpuLoad.exe --self-test
```

Both should finish with **SELF_TEST_PASS**. Entries marked **SIMULATED** are intentional. MemoryWatch checks a clean pass and two controlled changes. GpuLoad uses Microsoft's WARP software renderer for a small offscreen draw, checks the image, performs compute and readback, and verifies detection of a one-bit error. This confirms the checks work independently of GPU-PV.

## Build from the repository

Run **tools\guest-diagnostics\build.cmd** on a Windows host with Visual Studio C++ x64 tools and a Windows SDK. It builds only the diagnostics, using the static C++ runtime, and copies both launchers and this guide into **bin\diagnostics**. No App Sandbox build or driver installation is required.
