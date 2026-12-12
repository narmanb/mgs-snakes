# Retroid Pocket 5 Android performance

The target is sustained NTSC gameplay near 60 FPS on the Retroid Pocket 5 (Snapdragon 865, Adreno 650). The owner observed roughly 30 FPS in version 1.1.2 with drops near 20 and 16 FPS, even with texture packs off. Turning V-Sync off was slightly worse than Auto or On. The Android first-start resolution is 960p. Device results for this branch are pending.

## Build and install

The Android library contains code generated from the owner's US disc 1 at build time. The disc picker still needs the owner's copy at runtime. The public Actions job builds the host recompiler and the Android renderer. The signed game build runs locally or on an owner-controlled private runner with the disc already on its filesystem.

On Linux, install CMake 3.31.10 (the CI version), Ninja, a C++ compiler, PowerShell, Python 3, JDK 17+, zlib and zstd development packages, Android platform 35, build-tools 35.0.0, and NDK 27.3.13750724. Set `ANDROID_HOME`, `ANDROID_NDK_HOME`, and `JAVA_HOME`.

```sh
git submodule update --init --recursive
cmake -S . -B build/host -G Ninja -DCMAKE_BUILD_TYPE=Release -DR2_HOST_TOOLS_ONLY=ON
cmake --build build/host --target mgsrecomp
pwsh -File tools/build_android.ps1 -RP5 -Debuggable \
  -Disc /path/to/your/USA-disc1.rvz -HostRecomp "$PWD/build/host/mgsrecomp"
```

On Windows, build the host with `tools/build.ps1 -Target mgsrecomp` when using the project's usual toolchain. Pass its `mgsrecomp.exe` path and the disc path to the same Android script.

`build/TwinSnakesRecomp-rp5-performance.apk` installs as **Twin Snakes Recomp RP5**. It uses its own application ID, storage and sideload key so it can coexist with an installed release. Choose the disc again on first launch. Keep the RP5 keystore under `.android` to update that test app in place. The test app starts with its own settings, saves and shader cache.

For a private Actions build, label an owner-controlled Linux x64 runner `rp5-disc`. Install PowerShell, a compiler and the zlib/zstd development packages on that runner. Set the private repository variable `RP5_DISC_PATH` to the owner's local US disc 1. The workflow installs the SDK and build tools and writes the signed APK under `~/rp5-apks` or `RP5_APK_DIR`. Setting `RP5_BUILD_ON_PUSH=1` enables builds on pushes to `rp5-performance`. GitHub requires the workflow to exist on the private repo's default branch for manual dispatch. Use the dispatch **upload_apk** option for a private artifact.

## Variants and expected effects

| Change | RP5 starting point | What to measure |
| --- | --- | --- |
| Guest scheduling in `android_performance.cpp` | Request nice −6 after startup; use ADPF on Android 13/API 33+ when the service accepts a session. Affinity is opt-in. | Compare CPU time to wall time and run-queue delay. SDL already requests display priority. The extra boost can be denied. A fixed mask can hurt thermals or migration. |
| CMake and `build_android.ps1` | `a77` adds `-O3 -mcpu=cortex-a77` to the runtime and recompiled code. | Compare `baseline`, `o3`, and `a77` with identical settings. Larger generated code may hurt the instruction cache. `a77-thinlto` is an optional build experiment with higher compile/link cost. Android PIC and `-ffp-contract=off` are retained. |
| Aurora worker patch 0067 | Two pipeline workers with a nice floor of 0. GX and render workers use normal scheduler placement. | More room for gameplay threads can trade against cache preparation time. Compare cold-cache skipped draws and warm-cache settings. Aurora's shared-cache placement remains selectable. |
| Aurora timings patch 0068 and the bridge | Track slot and staging waits, frame-end GX drain, scene submission, surface acquire and present, copy and readback counts. | Distinguish producer stalls, surface blocking, and queue pressure. A staging wait or a slow submission alone cannot establish GPU execution time. |
| Aurora GX patch 0069 | Keep threaded GX and the existing 16-draw batch. Avoid sending a duplicate worker wake when the drain target is already published. | Compare GX wakes/frame and frame-time tails. The worker completion wait and buffer ownership still synchronize before reuse. Inline GX is a separate experiment. |

Use `-RP5 -Tuning baseline|o3|a77|a77-thinlto` with separate build directories provided by the script. Omitting `-RP5` keeps the ordinary ARM64 build and application ID.

| Startup override | Values |
| --- | --- |
| `R2_ANDROID_PERF_VERBOSE` | `1` for 3-second diagnostic windows. Standard windows are 30 seconds. |
| `R2_ANDROID_PRIORITY`, `R2_ANDROID_PERF_HINT` | `0` or `1` independently. |
| `R2_ANDROID_AFFINITY` | `off`, `big` (or `1`), `prime`. Uses the thread's permitted CPUs and readable capacity or frequency data. `prime` selects CPUs tied for the fastest eligible class. |
| `R2_ANDROID_SHADER_WORKERS`, `R2_ANDROID_SHADER_NICE` | 1–8 workers and a minimum nice in −20…19. Use −20 to keep inherited nice. Earlier default worker count was half the logical CPUs, clamped to 1–8. |
| `R2_ANDROID_RENDER_AFFINITY`, `R2_ANDROID_RENDER_PRIORITY` | `scheduler` or `cache` for both critical workers. `high` also requests nice −4 for them. |
| `R2_GX_THREAD`, `R2_ANDROID_GX_DRAW_BATCH`, `R2_ANDROID_GX_COALESCE_WAKE` | `0` inline or `1` threaded. Batch 1–64 and wake coalescing `0`/`1` apply to threaded GX. |
| `R2_UBER`, `R2_NO_PRECOMPILE` | Ubershaders `0` off or `1` hybrid. Set no-precompile to `1` to move cache compilation into gameplay. |

Set overrides with `-Env 'NAME=value;OTHER=value'` at packaging or pass them on launch to a **debuggable** build. Start a fresh app process for each run:

```sh
adb shell am start -n io.github.gminustwo.mgssnakes.rp5/io.github.gminustwo.mgssnakes.TwinSnakesRecompActivity \
  --es R2_ANDROID_PERF_VERBOSE 1
```

## First RP5 runs

Use the same save and 1–3 minutes of movement/camera changes in the same problem section. Keep the RP5 fan/power mode, V-Sync, MSAA and other graphics settings constant. Leave texture packs off. On each build, run the section once to warm its cache before recording sustained gameplay.

| Build | Internal resolution | V-Sync | GX | Cache | Purpose |
| --- | --- | --- | --- | --- | --- |
| 1.1.2 | 960p | Match earlier run | Threaded | Warm | Reported baseline, repeat if needed |
| RP5 A77 | 960p | Same | Threaded | Warm | First comparison |
| RP5 A77 | 480p | Same | Threaded | Warm | Separate resolution-sensitive work |
| 1.1.2 | 480p | Same | Threaded | Warm | Cross-check the baseline if resolution changes the result |
| RP5 A77 | 960p | Same | Inline | Warm | GX comparison if drains or wake activity look costly |
| RP5 A77 | 960p | Off | Best tested | Warm | Presentation comparison if acquire/present appear costly |
| RP5 baseline / O3 / A77 | Fixed | Same | Same | Warm | Compare compiler variants with identical runtime controls |
| RP5 A77 | Fixed | Same | Same | Cold versus warm | Compare ubershaders, precompile and worker count |

Exit from the game menu and send the newest `mgs_snakes_*.log` from `Android/data/io.github.gminustwo.mgssnakes.rp5/files/logs`. USB file transfer or `adb pull /sdcard/Android/data/io.github.gminustwo.mgssnakes.rp5/files/logs` exposes the logs. Use the start and end of one run together.

Confirm gameplay boot, controls, audio and normal game speed. Also check menu open/resume, codecs, cutscenes, widescreen, memory-card save/load, disc access, launcher and Android suspend/resume. Android save states belong to the running session. PAL should still use its own 50 Hz timing.

## Reading the logs and choosing the next change

- The existing `perf` line reports new-picture rate, guest busy time, bridge wait and actual present mode. The `rp5` lines add new-picture frame-time percentiles and absolute threshold counts. Guest busy time includes blocked work outside event idle. Compare it to the separate game-thread CPU clock.
- A large CPU cost per frame with little movement from 960p to 480p points toward guest CPU work. A large run-queue delay or a change with CPU placement/thermal state makes scheduling or clocks a stronger candidate. CPU placement is sampled at frame boundaries. Frequency is a spot reading for the most-sampled CPU. A zero frequency or −1 thermal/runqueue value means the device did not provide a useful reading.
- ADPF reports elapsed work minus measured event and bridge waits against the active VI frame budget. Menu and app background transitions close the session. Its availability and nice changes are logged, since Android may reject them.
- Look for slot/staging stalls and falling GPU workload when changing resolution. Surface acquire and present are logged separately. Neither is a GPU timestamp. Aurora's Tracy build can collect pass timestamps on supporting adapters using `-DTRACY_ENABLE=ON` in the Android CMake cache. Android retains the watchdog's stall duration log. For stacks, use Simpleperf on the debuggable APK with the matching unstripped `libmain.so`.
- EFB/XFB counts describe commands sent, and readback time includes draining, mapping, and conversion when those steps run. The renderer already uses GPU copies for ordinary XFB presentation. Synchronous readback is a separate bridge path. Preserve that path until a capture shows which callers need changes.
- Compare pipeline queue depth, pipelines built and skipped draws in cold and warm windows. SDL owns the audio worker. Aurora has a render worker, a FIFO worker in threaded mode, and background pipeline and cache-writer threads. The runtime has separate host workers for input, timers, saves and network tasks. The guest threads are fibers on one game host thread.

The Android build uses optimized RelWithDebInfo by default, with Dawn's release choices for validation and its existing Vulkan/Adreno toggles. Aurora has two frame slots, five staging buffers and a staging remap path with a queue progress pump. The first pass measures these waits while retaining the existing queue depth, surface policy and synchronization. The guest memory and VM fast paths already handle endian conversion, quantized paired singles, native MEM1 memcpy and guest event timing. Select guest/helper changes using an on-device profile. Sustained performance and PGO are deferred until that comparison.

## Toolchain verification

With NDK r27d and Android API 29 as the native target, the host recompiler built, the Android renderer linked, and the changed runtime sources compiled in all four variants. A small AArch64 helper check emitted byte-reversal instructions and separate floating-point multiplies and adds. The FIFO wake policy was exercised with synthetic command input in both GX modes at batch sizes 1, 16 and 64. The Android packaging pipeline compiled the Java code and signed and verified an APK containing a test library. The gameplay APK build stops at the required US disc data, so these checks do not provide device timings or a gameplay smoke test.

## Upstream merge points

Keep this work on `rp5-performance`. Recheck the Aurora patches against the pinned submodule whenever upstream updates the worker types, FIFO publication, frame-slot ownership or renderer timing API. The build flags and Android SDK assumptions live in `CMakeLists.txt` and `tools/build_android.ps1`. The guest lifecycle and measurements are in `main.cpp`, `profiler.cpp`, `android_performance.cpp` and the GX bridge. Upstream changes to those entry points should be rechecked in an Android build and an RP5 smoke run.

## First device results (2026-12-12, build e025df57d0, RP5 A77, NTSC USA disc 1)

These are unmatched scenes from five sessions, not an A/B against 1.1.2. They show where to measure next, not how much any change gains.

| Window end | EFB | FPS | Draws/frame | Game thread busy | Game CPU ms/frame | Spot freq MHz |
| --- | --- | --- | --- | --- | --- | --- |
| 14:17:56 | 960p | 29.6 | 4,919 | 66% | 21.85 | 2419 |
| 14:18:27 | 960p | 40.2 | 2,331 | 59% | 13.97 | 2054 |
| 14:23:07 | 960p | 41.8 | 3,100 | 60% | 13.61 | 2419 |
| 14:28:20 | 480p | 29.6 | 3,041 | 46% | 14.89 | 2419 |
| 14:28:50 | 480p | 29.5 | 4,506 | 56% | 18.02 | 1862 |
| 14:29:15 | 480p | 30.0 | 3,485 | 46% | 14.96 | 1574 |
| 14:30:33 | 960p | 35.3 | 4,285 | 66% | 16.68 | 2419 |

- **Game-thread CPU follows the draw count, not the resolution.** In gameplay windows it is about 3–5 µs per draw plus a fixed 5–7 ms. 480p windows sit on the same line as 960p ones. The spot frequency varies from 1.6 to 2.4 GHz, which also scales CPU time and is only one reading per window.
- **Display and renderer back-pressure are small.** Frame slot and staging waits are 0.00 ms/frame, display wait is about 0.3 ms/present, and the run queue is 0.15–0.65 ms/frame with thermal severity 0. These windows do not show the game waiting on the GPU or the scheduler.
- **The frame rate is quantized to the 60 Hz retrace.** In the slow windows every new frame took over 16.67 ms (for example 890 of 890), with p50 near 33.8 ms. At 21.85 ms the 14:17:56 window cannot make 60 at all. In the 480p windows the game thread was idle about half of each 33 ms frame and still held 30. The average of 14.9–18 ms is at or above the 16.67 ms budget, so frames regularly miss a retrace. Whether the game then holds itself at 30 is its own pacing, which these counters cannot show. A per-frame distribution of game-thread CPU would.

### Which counters overlap

- *Game thread busy* is wall time minus guest event idle. It contains *presenting* (Aurora's end of frame on the game thread) and *waiting for the renderer* (`g_auroraWaitTb`: bridge GX drains plus frame-begin waits).
- The `rp5` lines' *GX drain* and *begin* ms/frame are components of *waiting for the renderer*. *End GX drain* is measured inside Aurora's end of frame, so it is likely part of *presenting*.
- *Game CPU ms/frame* is the thread's CPU clock. It includes guest code, the bridge's GX translation and the CPU side of presenting. It leaves out time blocked in those waits.
- *Surface acquire/present*, *display wait* and *scene queue submit* are host timings on the render worker. None of them is a GPU timestamp.

### Next measurement: guest work versus graphics preparation

Split *game CPU* into the bridge's GX command translation and everything else, in the same window. One way is to accumulate `tbNow()` ticks inside `rt::execute` / `cpRun` in `gx_bridge.cpp`, minus the drains `gpSync` already counts, and log *guest ≈ CPU − GX translation*. Gate it on `R2_ANDROID_PERF_VERBOSE` because it adds a timer read per command batch. Run it on a warmed, repeatable route with the 3-second windows and a fixed camera at each spot. Use the same spots at 960p and 480p. If the translation share is large, the bridge is the target. If it is small, Simpleperf on the debuggable APK with the matching unstripped `libmain.so` points at the recompiled functions.

### Crash fix to test on the device (separate from performance)

Commit "android: make Java calls from guest fibers on the SDL thread's stack" moves SDL's cursor, relative mouse, rumble, URL and window calls, plus the activity's Java methods, onto the SDL thread's own stack when the game calls them. The session log names both stacks once at startup (`thread` line: `Android: SDL thread stack …`). Smoke tests:

- Open and close the menu with the controller and with touch, several times, including a tap in the menu.
- Switch between 960p and 480p repeatedly in the menu, then choose Resume Game.
- Send the app to the background and bring it back, both in gameplay and with the menu open.
- Check that rumble and an opened link (if a menu row has one) still work.
