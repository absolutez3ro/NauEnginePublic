# GPU profiler

Measures the same scene with the UI drawn by GPU 0 and by GPU 1 (`nau::mgpu`), so the modes can be compared: GPU time
of every pass on every GPU, the cost of transfers between the GPUs and the CPU frame time.

Code: `engine/core/modules/gpu_profiler` (static library `GpuProfiler`, linked by Graphics and by the Mgpu module).
Its header `nau/gpu_profiler/gpu_profiler.h` has only plain C++ types, so the Mgpu module uses it without seeing Nau's
headers.

## Enabling

The profiler is off by default and then costs one `bool` check per timer. It is configured with environment
variables:

| Variable | Default | Meaning |
|---|---|---|
| `NAU_GPU_PROFILER` | `0` | `1` enables the profiler |
| `NAU_GPU_PROFILER_CSV` | `gpu_timings.csv` | CSV output, relative to the working directory |
| `NAU_GPU_PROFILER_LOG_EVERY` | `300` | averages in the log every N frames, `0` = never |
| `NAU_GPU_PROFILER_WARMUP` | `120` | the first N frames are not measured |
| `NAU_GPU_PROFILER_MAX_PENDING` | `8` | frames waiting for the results of one GPU |
| `NAU_GPU_PROFILER_TIMEOUT_FRAMES` | `64` | a frame whose results have not arrived after N frames is dropped |
| `NAU_GPU_PROFILER_TIMEOUT_MS` | `2000` | ... or after N milliseconds |
| `NAU_VSYNC` | on | `0` switches vsync off (DX12 driver) |

**Switch vsync off for measurements** (`NAU_VSYNC=0`): with vsync the frame time is bound to the refresh rate of the
display and both modes show the same frame rate. The profiler warns in the log when vsync is on. Without vsync the
swapchain presents with `DXGI_PRESENT_ALLOW_TEARING` when the adapter supports it, so the frame rate is not limited in
windowed mode either. The driver logs `DX12: vsync on|off` at start.

PowerShell, `SceneBaseSample` from the `win_vs2022_x64_mgpu` preset:

```powershell
$env:NAU_GPU_PROFILER = "1"
$env:NAU_VSYNC = "0"
$env:NAU_GPU_PROFILER_CSV = "C:\temp\run.csv"
Start-Process build\win_vs2022_x64_mgpu\bin\Release\SceneBaseSample.exe -WorkingDirectory samples\sceneBase
```

## Measurement method

- `NAU_VSYNC=0`, otherwise both modes run at the refresh rate of the display.
- **Do not resize the window during a run.** A resize recreates the render targets and recomputes the environment
  cubemaps (`compute_env_cubemaps`): single frames of ~700 ms on GPU 0 that distort the mean and the tail. Set the size
  before the run, and skip the first seconds (warmup).
- Same scene, same camera, same window size in both runs; the laptop on mains power, nothing else heavy running.
- Laptop GPUs and CPUs change their clocks with temperature: alternate the runs (UI on GPU 0, on GPU 1, on GPU 0, on GPU 1) instead of
  doing all runs of one mode first, and compare the spread between runs of the same mode with the difference between
  the modes.

`NAU_FRAME_TIMES_CSV=<path>` writes the CPU time of every frame (`frame,ms`) independently of `NAU_GPU_PROFILER`; it
costs the same with the profiler on and off and is used to measure the overhead of the profiler itself.

## Overhead of the profiler

Measured on the previous version of the Mgpu module (shadows and DOF on the second GPU), on NVIDIA RTX 3050 Ti Laptop
and Intel Iris Xe; the profiler itself has not changed since. CPU frame time from `NAU_FRAME_TIMES_CSV`,
`SceneBaseSample` Release, `NAU_VSYNC=0`, window 650x650 never resized, 60 s per run, the first 10 s skipped, runs
alternated, laptop on mains power.

After stage 1 (synchronous CSV, every framegraph node timed on GPU 0), ms:

| Run | `NAU_GPU_PROFILER` | Frames | Mean | Median | p95 | p99 |
|---|---|---|---|---|---|---|
| off 1 | 0 | 13587 | 3.544 | 3.265 | 6.202 | 7.414 |
| on 1 | 1 | 14866 | 3.292 | 3.212 | 3.981 | 5.753 |
| off 2 | 0 | 15325 | 3.196 | 3.184 | 3.826 | 4.133 |
| on 2 | 1 | 14635 | 3.351 | 3.241 | 4.479 | 5.855 |

The overhead is below the noise of the machine: the two runs without the profiler differ more (mean 3.54 vs 3.20 ms,
p95 6.2 vs 3.8 ms) than the runs with and without it, and the medians are within 0.06 ms (about 2%). The p95 of a single
run on this laptop is not stable enough to show a difference of that size.

After stage 5 (asynchronous CSV writer; GPU 1 scopes and transfers measured as well, ~650 000 CSV rows per 60 s run,
0 records dropped), same method, ms:

| Run | `NAU_GPU_PROFILER` | Frames | Mean | Median | p95 | p99 |
|---|---|---|---|---|---|---|
| off 1 | 0 | 14861 | 3.269 | 3.206 | 3.962 | 5.741 |
| on 1 | 1 | 14950 | 3.274 | 3.201 | 3.994 | 5.558 |
| off 2 | 0 | 15239 | 3.217 | 3.192 | 3.897 | 4.428 |
| on 2 | 1 | 14803 | 3.313 | 3.217 | 4.157 | 5.848 |

These runs were quieter than the first ones (the two runs without the profiler are within 0.05 ms in mean and 0.07 ms
in p95). The medians of all four runs are within 0.025 ms; with the profiler the mean is ~0.05 ms higher (~1.5%) and
the p95 0.03-0.26 ms higher. The overhead of a measured frame is in the order of 0.05 ms on the render thread.

## What is measured

- **GPU 0, every render graph node**, by node name (`/CSM_0`, `/fill_gbuffer_0`...): the framegraph executor
  (`daBfg/runtime/nodeExecutor.cpp`) wraps every node in `NAU_GPU_TIMER`, through the timestamps of Nau's driver.
- **`Frame`** on GPU 0: the whole frame, from `beginFrame()` to the end of the last node.
- **`cpu_frame`**: CPU time between the ends of two neighbouring frames (QueryPerformanceCounter, the present follows).
  The comparison of the modes is based on this value; GPU times explain where the time goes.
- **CPU timers** (`NAU_CPU_TIMER`): none are placed in the engine at the moment; the macro is there for CPU parts of a
  pass.

The UI nodes of GPU 0 (`render_graph.cpp`, `mgpu_nodes.cpp`):

| Node | What |
|---|---|
| `/ui_layer_begin_0` | clears the UI texture of the separate pass; with the UI on GPU 1 also copies GPU 1's layer from the shared heap into a texture of Nau |
| `/debug_gui_0` | ImGui drawn by GPU 0 (zero while GPU 1 draws ImGui) |
| `/nau_gui_0` | cocos drawn by GPU 0 |
| `/ui_composite_0` | the separate pass: blends GPU 1's layer and the UI textures of GPU 0 over the scene, with the blur (F6) of the layers of GPU 0 |

A GPU time of a node only covers the work recorded through Nau's driver. Work that the Mgpu module submits to its own
queues is measured by the module itself.

## Raw D3D12 queues

Queues that do not belong to Nau's driver (the Mgpu module: its queues on GPU 1 and its own device and queues on GPU 0)
are measured with `D3D12TimestampSource` (`nau/gpu_profiler/d3d12_timestamp_source.h`, Windows only, included only by
`.cpp` files that already use D3D12). Each source owns a query heap, a readback buffer and a fence on the device of its
queue and is registered with the GPU index and a queue name, so one physical GPU can have several sources (`queue`
column). Direct and compute queues use `D3D12_QUERY_HEAP_TYPE_TIMESTAMP`, copy queues
`D3D12_QUERY_HEAP_TYPE_COPY_QUEUE_TIMESTAMP` when `D3D12_OPTIONS3::CopyQueueTimestampQueriesSupported` is set; otherwise
the copy queue is not measured and the log says so. Every source uses the frequency of its own queue: on the test laptop
the Intel queues tick at 19.2 MHz and the NVIDIA queues at 1 GHz.

The owner of the command list drives the source: `setCommandList(list)` before the timers, `resolve()` before
`Close()`, `setCommandList(nullptr)`, then `submitted()` after `ExecuteCommandLists`. Nothing waits for the GPU: values
are read once the source's fence has passed.

### UI on the second GPU

| Pass | GPU / queue | What |
|---|---|---|
| `cocos_gpu1` | `1` / `gfx1.ui` | cocos drawn by GPU 1 into the layer, with the passes into cocos textures of that frame (`mgpu_cocos_renderer.cpp`) |
| `imgui_gpu1` | `1` / `gfx1.ui` | ImGui drawn by GPU 1 into the layer, over cocos (the order of GPU 0) |
| `ui_blur_gpu1` | `1` / `gfx1.ui` | the blur of the UI layer on GPU 1, before the copy to GPU 0 (`mgpu_ui_layer.cpp`) |

Cocos on GPU 1: while GPU 1 draws the layer, the Nau backend of cocos records each frame (`capture_nau.h`) instead of
drawing it into the frame on GPU 0: the render state, samplers, vertex layout and targets as GPU 0 would get them, plus
the vertex, index and constant bytes. GPU 1 translates them the way drv3d_DX12 does, so both GPUs draw the same
pixels (one difference: drv3d_DX12 writes all color channels, NAU-1797; GPU 1 applies the write mask). Passes into cocos
textures (RenderTexture) are drawn on both GPUs, so GPU 0's textures stay valid. GPU 1 keeps copies of the cocos
textures: a texture is sent whole the first time, then only the regions cocos writes. Every recorded frame reaches
GPU 1, also when GPU 1 is busy or the layer is kept (NAU_UI_GPU1_CACHE), so the copies never miss a change; a frame
GPU 1 cannot draw is drawn by GPU 0 and the reason is shown in the settings window. A failed frame on GPU 1 drops its
copies and the next frame sends them again; a lost GPU 1 is initialized again after a few seconds.

The source only adds timestamps to the module's command lists and signals its own fence after the module's signal; it
adds no CPU wait and does not change the order of the module's fences.

The Mgpu UI layer also logs, every few seconds, layers per second, the latency of a layer (from the ImGui frame to the
frame of GPU 0 that shows it) and the time of the copy between the GPUs, measured on the CPU; the same values are shown
in the "UI layer and MGPU" section of `SceneBaseSample`.

## Transfers between GPUs

```cpp
{ NAU_GPU_TRANSFER_SRC("ui_layer", 1, 0, token, source1); /* copy on GPU 1 */ }
{ NAU_GPU_TRANSFER_DST("ui_layer", 1, 0, token, source0); /* copy on GPU 0, maybe frames later */ }
GpuProfiler::instance().markTransferConsumed("ui_layer", token); // in the frame that uses the result
```

Each half is timed on the GPU and the queue that executes it. The halves are matched by **name and token**, not by
the frame: a layer can be drawn and sent in one frame and used by GPU 0 frames later. A
transfer is written once both halves have arrived and the result was used (or the module discarded
it), with these rows, all with the frame that started the transfer and its `age`:

| Row | `gpu` | Value |
|---|---|---|
| `name/src` | source GPU | time of the source half on its queue |
| `name/dst` | destination GPU | time of the destination half on its queue |
| `name/sum` | `1>0` | `src + dst`: pure GPU work of the transfer |
| `name/span` | `1>0` | from the start of `src` to the end of `dst` on the CPU clock, through `GetClockCalibration` of both queues: includes waiting for fences, queues and the CPU between the halves; only when both queues are calibrated |

`age` is the number of frames between the frame that started the transfer and the frame that used its result (0 for a
synchronous transfer).

Counters in the summary at shutdown: `complete`; `unused` (the module discarded the result, e.g. a layer superseded by
a newer one, or it was never used); `incomplete` (a half did not arrive within `NAU_GPU_PROFILER_TIMEOUT_FRAMES`: lost
with a dropped frame, or a bug in the module); `in flight at shutdown`. Transfers that started during the warmup are not
written.

The transfers of the UI layer are not marked with these macros yet: the copy between the GPUs is visible in the log of
the UI layer and inside `/ui_layer_begin_0`, but not as `ui_layer/src`, `/dst`, `/sum`, `/span` rows.

`GpuProfilerD3D12Check` (built with `NAU_CORE_TESTS`) checks the source on every hardware adapter of the machine:
direct, compute and copy queue, 64 MB buffer copy per frame, including a source unregistered while its last frame is
still in flight. Exit code 0 means every supported queue was measured.

When a source is unregistered (the UI layer switched off, `D3D12TimestampSource::shutdown`), the values its GPU has
already written are taken at once: the module waits for its GPUs before it shuts down, so nothing measured is lost.

## CSV

```
frame,pass,gpu,queue,ms,mode,features,age,bytes
```

| Column | Meaning |
|---|---|
| `frame` | profiler frame number |
| `pass` | node or timer name |
| `gpu` | `0`, `1`, or `cpu` for CPU timers and `cpu_frame` |
| `queue` | queue the time was measured on (`gfx0`: Nau's graphics queue), `cpu` |
| `ms` | milliseconds |
| `mode` | `2gpu` when at least one feature used a result of GPU 1 in that frame, else `1gpu` |
| `features` | where each feature actually ran in that frame, sorted by name: `imgui_blur=off;ui_blur=off;ui_layer=gpu1` |
| `age` | for transfers: frames between the start of the transfer and the use of its result |
| `bytes` | for transfers: payload size in bytes (logical size of the copied data), for the bandwidth `bytes / ms` |

GPU rows are written a few frames after their frame, once the GPU has written the timestamps; rows are not sorted by
frame.

The file is written by a background thread. The render thread puts fixed-size records (20 bytes: frame, name id,
GPU, queue, kind, mode, age, ms, bytes) into a lock-free single-producer single-consumer ring of 65 536 records and
never waits: when the ring is full the record is dropped and counted. Names are replaced by ids; a new name is handed to
the writer thread once (names are rare, the mutex of that hand-over is not taken for ordinary records). The thread wakes
up every 20 ms, formats the records and writes them through a 1 MB file buffer; at shutdown it writes everything still
queued and stops. Dropped records appear in the log as soon as they grow (with the periodic averages) and in the
summary at shutdown (`CSV: N records dropped`).

## Mode of a frame

The mode is the **actual** path of every frame, not the requested one. The engine reports where each feature ran
(`GpuProfiler::setPlacement`):

| Feature | Set in | `off` | `gpu0` | `gpu1` |
|---|---|---|---|---|
| `ui_layer` | `render_graph.cpp`, `mgpu_nodes.cpp` | UI straight into the frame | UI in the separate pass of GPU 0 | ImGui of this frame comes from GPU 1 |
| `ui_blur` | `render_graph.cpp` | no blur of the UI drawn by GPU 0 | GPU 0 blurs its UI layers in the separate pass | - |
| `imgui_blur` | `render_graph.cpp`, `mgpu_nodes.cpp` | ImGui not blurred | blurred by GPU 0 | the shown layer of GPU 1 was blurred |

A frame is `2gpu` only when a result of GPU 1 was really used in it. With M+U switched on but the second GPU not ready
yet, or before its first layer has arrived, frames are `1gpu` with `ui_layer=gpu0`. Switching M+U, F7 or F6 during a run
shows in the following frames. All rows of a frame carry its mode and features (GPU rows, CPU rows, and the transfers
started in it).

## Run metadata

Next to the CSV the profiler writes `<csv name>.json` at start (`"complete": false`) and completes it at shutdown:

- `build`: commit, branch and `local_changes` (tracked files modified) at build time, preset (build directory), config;
- `adapters`: name, PCI id and driver version of GPU 0 and GPU 1;
- `resolution`: the render resolution with the frame of every change (more than one entry: the window was resized);
- `settings`: vsync, `NAU_VSYNC`, driver, whether Mgpu is linked;
- `profiler`: warmup, pending frames, timeouts;
- `start_time`, `end_time`, `duration_s`, `power_at_start`, `power_at_end` (mains or battery);
- `frames`, measured frames per mode and per features, and the counters of the summary.

## Comparing runs

`tools/scripts/compare_gpu_timings.py` compares runs; the first one is the baseline. `a.csv+b.csv` pools repeated
runs of one configuration. It uses the frames with the dominant `features` of each run and drops 60 frames after every
change of `features` (`--settle-frames`), so the frames before a key press do not mix in.

```powershell
py tools/scripts/compare_gpu_timings.py `
  runs\ui_gpu0_1.csv+runs\ui_gpu0_2.csv runs\ui_gpu1_1.csv+runs\ui_gpu1_2.csv `
  --label "UI GPU0" --label "UI GPU1" --md summary.md --json summary.json
```

The summary has:

- the runs (mode, features, frames used, resolution, vsync, commit);
- **warnings** when runs differ in features, resolution, commit, local changes, vsync, preset or configuration,
  adapters or drivers; when a run was built with local changes, not on mains power, resized, with vsync, or had many
  frames of other features;
- **CPU frame time** (`cpu_frame`): mean, median, p95, p99, FPS and the change against the baseline. This is the
  comparison of the UI on GPU 0 and on GPU 1;
- **shadow atlas from the second GPU** (only for runs with a `csm_atlas` transfer, from the previous version of the
  module): share of frames that got a new atlas and the age of the atlas on screen;
- CPU timers, GPU passes (mean / median / p95), transfers (src, dst, sum, span with payload and GB/s).

The JSON has the same numbers plus the metadata of every run and SHA-256 of the source files. CSVs and summaries of runs
stay outside the repository.

### Two runs, step by step

1. Build `win_vs2022_x64_mgpu` Release from a clean tree (otherwise `local_changes` is true and the summary warns).
2. Same window size, laptop on mains power, nothing else heavy running.
3. For each configuration, start `SceneBaseSample` with `NAU_GPU_PROFILER=1`, `NAU_VSYNC=0` and its own
   `NAU_GPU_PROFILER_CSV`; set the mode with the environment (`NAU_UI_GPU1=1`: ImGui on GPU 1, `NAU_UI_LAYER=0|1`:
   separate pass of GPU 0, `NAU_UI_BLUR=1`: UI blur) or with the keys (M+U, F7, F6); for a heavier UI start with
   `--workshop`; keep it running for a minute; close the window. Alternate the configurations and repeat them.
4. Run the script on the CSVs.

## Robustness

- Results are read without waiting. Every GPU has its own queue of frames waiting for results. When it is full, the
  frame is not measured on that GPU and the `skipped` counter grows.
- A frame whose results do not arrive in time (a lost device, a bug in the module) is dropped with a log line and counted
  as `timed out`; the profiler never blocks rendering. "In time": `NAU_GPU_PROFILER_TIMEOUT_FRAMES` frames, or
  `NAU_GPU_PROFILER_TIMEOUT_MS` once more than `NAU_GPU_PROFILER_MAX_PENDING` frames have passed (Nau's driver finalizes
  its queries as frames go on, so a CPU stall alone must not drop a frame).
- The log gets a summary at shutdown: frames measured, skipped, timed out, still in flight at shutdown; transfers
  complete, unused, incomplete; CSV records dropped.
- `GpuProfilerD3D12Check` also pushes 200 000 records in one frame: the ring overflows, the render thread does not wait,
  written + dropped = pushed, no broken rows.

## Limitations

- One process-wide profiler, used from the render thread only. It lives in a static library linked by Graphics and by
  Mgpu; this works because Mgpu is static too (it is only built with `NAU_ENABLE_MGPU`, which requires static
  libraries). A shared Mgpu would need the profiler exported from one module.
- The CPU frame time is measured at the end of the frame, before the present; with vsync on it is bound to the refresh
  rate.
- The copy of the UI layer between the GPUs is not yet marked as a transfer (see above).
- Timestamps of different GPUs and different queues are never subtracted from each other; they are related only through
  the clock calibration to the CPU counter.
