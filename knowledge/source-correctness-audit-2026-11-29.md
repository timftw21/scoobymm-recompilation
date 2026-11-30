# Source correctness audit, November 29, 2026

Reviewed all 73 files under `src/` at `8e2fceee72e3244fd67816544a4087a6ad861f16`. The audit found 12 issues. The highest priorities are an installer cleanup that can delete unrelated files, an XBE loader that can erase a resident section, guest memory that stays accessible after release, and a generation report that overstates its verification of 314 indirect transfers.

## Repair verification

The numbered findings below describe the original revision. The repair was checked against the supplied English/French/German XISO and the Windows x64 implementation. The supported `default.xbe` has SHA-256 `6B2451C01E2432BAB5E3AA0C9DFE2EB03F842C67F1417CBA158DD7A5C4AED75B`. [Target manifest](supported_target.json)

Strict generation lowered all 6,683 mapped functions, verified the disc modules, and exited with status 3. It wrote the analysis report and emitted zero game C++ files. The report marks all 314 residual indirect transfers as `globally_bounded`, with `complete: false` and `per_site_targets_verified: false`. The instruction at `0x00011938` is `FF 11` in both the report and the executable. Generating the development build with the explicit `--allow-partial` flag kept the same results and emitted the guarded code. Individual target evidence for those 314 sites remains open. [Generator](../src/xbox/batch.cpp)

| Finding | Native verification after the repair |
| --- | --- |
| 1. Setup ownership | The packaged installer refused a fresh destination containing `.installing-backup` and preserved its sentinel file. During an update it also preserved a numeric staging directory carrying a marker for a different directory. It recovered a correctly marked interrupted install without following a junction into another folder. [Staging checks](../src/installer.cpp#L364) |
| 2. Section lifetime | All ten preloaded sections started with one reference. Every shared-page counter agreed with the XBE section headers. A guest write to `DOLBY` survived the additional load and unload. Loading `$$XTIMAGE` exposed bytes matching the disc. Unloading it blocked its private page and preserved the page shared with `DOLBY`. [Loader](../src/xbox/xbe.cpp#L118) |
| 3. Page protection | The native memory interface rejected writes to a read-only page through the primary address, both RAM aliases, an atomic operation and a write crossing a page boundary. Two actual compiled XBE routines, the getter at `0x0001C7B0` and the byte-swap at `0x000172E0`, exercised reads and writes. Decommit and release blocked access, and allocating again returned zeroes. The offline report also handled inaccessible instruction and stack pointers. [Guest memory](../src/xbox/cpu.h) |
| 4. Indirect transfers | Strict and development generation produced the site-level results recorded above. The disc bytes at `0x00011938` matched the instruction in the report. [Generator](../src/xbox/batch.cpp) |
| 5. Pipeline cache | An offscreen D3D11 run prepared 1,030 combinations of inactive stencil masks, then more than 1,024 distinct active sampler configurations. It rendered a draw using the original state after eviction and recovered its sampler values. [Pipeline cache](../src/xbox/render.cpp#L1452) |
| 6. Reinstall with a retained profile | The packaged installer installed into a profile-only folder, uninstalled, and installed again into the same folder. The test save and a nondefault render setting survived. The extracted executable matched the supported XBE. All setup runs used scratch folders and referenced the supplied disc. [Destination checks](../src/installer.cpp#L377) |
| 7. File offsets | Two successive two-byte reads from the disc executable, first with a null offset and then with `-2`, returned `XBEH`. Two writes using the same convention produced the same four bytes in a scratch file. An asynchronous handle rejected the implicit position. [File bindings](../src/xbox/boot.cpp) |
| 8. Volume space | A four-byte write used one 16 KiB cluster. A 32 KiB reservation used two, and releasing it restored both. The shared archive rejected an additional 8 MiB reservation that exceeded its quota. A new storage session recovered the saved bytes and occupied cluster. Marking one additional cluster in a raw FATX allocation table reduced that volume's available count by one. The data volume retains its physical partition size and reports availability within the 128 MiB backing limit. [Storage implementation](../src/xbox/boot.cpp) · [FATX allocation layout](https://aerosoul94.github.io/blog/2020/02/25/fatx-reading-and-recovery.html) |
| 9. Border color | Submitted `0xA1336699` on stage 0 and `0xFF224466` on stage 3. Read back both D3D11 samplers after a draw and checked border addressing and all four normalized channels. The XBE writes the border-color command at `0x001168A9`. [NV2A state](../src/xbox/gpu.cpp#L348) · [D3D11 sampler](../src/xbox/render.cpp#L1512) |
| 10. Text records | All 195 original tables extended with their disc fonts. Every emitted offset was in order and within bounds. The original record bytes were preserved. Separate copies with descending and out-of-range offsets both took the fallback. [Text overlay](../src/xbox/recomp_options.cpp#L776) |
| 11. Indexed widescreen draws | Used the original 11-token screen transform at `0x00121AC0`. Unused screen-edge vertices had no effect on an interior triangle. Three submitted indices spanning 100 vertex slots correctly identified a full-width draw. [Width calculation](../src/xbox/gpu.cpp#L383) |
| 12. CPU timing | All five scene recordings used the v2 report. Each recorded one aggregate game-thread CPU duration and 60 individual cycle counts. The CSV contained 60 frame rows. [Recorder](../src/xbox/play_diagnostics.cpp#L325) |

The Windows scene checks used the same 1× render scale, widescreen window, 360 Hz cap and 60 measured presentations per scene as the original audit.

| Scene | Presentations/s | Frame median, ms | Frame p99, ms | CPU time over 60 scanouts, ms |
| --- | ---: | ---: | ---: | ---: |
| Menu | 360.42 | 2.778 | 3.460 | 31.250 |
| Library | 353.01 | 2.858 | 3.675 | 156.250 |
| Walk | 329.79 | 2.998 | 4.521 | 171.875 |
| Ghost approach | 192.72 | 5.137 | 6.599 | 296.875 |
| Movie | 29.97 | 33.367 | 50.066 | 2000.000 |

The rebuilt native diagnostic reached `0x000115D0` at 16,623 checkpoints in English, French and German. Its dialogue check processed `SCO506EN.XB` with one and two available packet slots. Both schedules consumed 22,284 bytes in 20 packets and completed at audio frame 43,120 at 48 kHz.

The native probe and scene outputs are in the local build directory. The strict and development `batch.json` files had identical SHA-256 hashes. [Native checks](../build/repair-audit-20261129/probe.log) · [Installer check](../build/repair-audit-20261129/setup.log) · [Scene measurements](../build/repair-audit-20261129/scenes.log) · [Generation report](../build/generated-audit-repaired/batch.json)

## Findings

### 1. High — Setup can recursively delete an unrelated directory

A fresh install accepts a destination containing only names beginning with `.installing-`. After checking the media and taking the setup lock, it recursively removes every ordinary directory with that prefix. An existing directory named `.installing-backup` qualifies even if this installer never created it. The lock establishes exclusive access during setup but supplies no evidence of ownership. This follows directly from both predicates in the source. A marker recorded by the installer, tied to its staging directory, would allow cleanup of interrupted installs while preserving unrelated files. [Destination check and cleanup](../src/installer.cpp#L361) · [Cleanup call](../src/installer.cpp#L418)

### 2. High — Loading and unloading a preloaded section can erase live data

All ten sections flagged for preload in the verified XBE have a zero section reference count on disc. Startup copies their bytes and leaves that count and the shared-page counts untouched. A subsequent `XeLoadSection` therefore reloads the bytes. Its matching `XeUnloadSection` clears them. In a native probe, the resident `DOLBY` section began with `0x00050C08`. After a guest write changed that word, loading the section restored `0x00050C08`, and unloading it returned success and left `0x00000000`. Both calls appear in the XBE at `0x00013F96` and `0x00013FB5`. Startup should acquire the initial reference through the same section bookkeeping used by subsequent loads. Cxbx-Reloaded independently implements preload this way. [XBE loader](../src/xbox/xbe.cpp#L111) · [Kernel section services](../src/xbox/boot.cpp#L1453) · [Cxbx preload](https://github.com/Cxbx-Reloaded/Cxbx-Reloaded/blob/master/src/core/kernel/init/CxbxKrnl.cpp) · [Cxbx section counts](https://github.com/Cxbx-Reloaded/Cxbx-Reloaded/blob/master/src/core/kernel/exports/EmuKrnlXe.cpp#L65-L92)

### 3. High — Guest writes succeed on read-only pages and reads succeed after release

The `NtAllocateVirtualMemory` binding ignores its protection argument. `NtFreeVirtualMemory` clears the blocked flag when releasing the reservation. A native probe reserved and committed a 4 KiB `PAGE_READONLY` page at `0x01F60000`, wrote `0x12345678` through the guest memory interface, released the region with `MEM_RELEASE`, and read the same value back. Both kernel calls reported success. The verified XBE calls these imports at `0x00014521` and `0x00014590`. Track reservation, commitment and access rights per page, including accesses through RAM aliases. [Allocation and release](../src/xbox/boot.cpp#L2096) · [Guest access interface](../src/xbox/cpu.h#L140) · [Xbox kernel declarations](https://raw.githubusercontent.com/XboxDev/nxdk/master/lib/xboxkrnl/xboxkrnl.h) · [Allocation contract](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/ntifs/nf-ntifs-ntallocatevirtualmemory) · [Release contract](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/ntifs/nf-ntifs-ntfreevirtualmemory)

### 4. High — Strict generation declares 314 indirect transfers verified without establishing their individual destinations

The generator reclassifies every residual `runtime_dispatch` binding as `address_taken`. All such sites use one global check that excludes compiled XBE routines whose addresses never appear in the image. The final verification condition accepts the new classification. The existing report for the verified executable sets both `complete` and `per_site_targets_verified` to `true` and counts 314 `address_taken` sites. One is the `FF 11` indirect call at `0x00011938`, confirmed on disc and in the generated C++. Runtime dispatch still checks that a destination is available. The global check cannot establish that this particular call can reach it. Record these sites as globally bounded and leave per-site verification open until each site's destination evidence is available. [Reclassification](../src/xbox/batch.cpp#L2802) · [Guard and completion condition](../src/xbox/batch.cpp#L2857) · [Runtime dispatch](../src/xbox/cpu.cpp#L74)

### 5. Medium — A full pipeline cache stops rendering valid draws

`Renderer::prepare` throws on the 1,025th distinct pipeline key. There is no eviction. Even with stencil testing disabled, both stencil masks participate in the key. An offscreen D3D11 probe prepared 1,024 configurations differing only in those inactive masks. The next failed with `Pipeline cache limit reached`. Ordinary guest draws call this same function. Canonicalizing inactive fields reduces duplicates. A bounded cache also needs to reclaim entries once queued draws no longer need them. The five sampled game scenes did not exhaust this cache. [Cache key](../src/xbox/render.cpp#L161) · [Capacity check](../src/xbox/render.cpp#L1446) · [Guest draw path](../src/xbox/gpu.cpp#L485)

### 6. Medium — Keeping preferences on uninstall blocks reinstalling into the same folder

Uninstall preserves `data/user` and removes `install-manifest.txt`. Setup rejects a nonempty destination without that manifest. Running the packaged installer against a scratch directory containing only `data/user/settings.cfg`, with the supported image in reference mode and registration disabled, exited 1 with “Choose an empty folder, or the folder containing an existing installation.” This reproduced the destination check without touching an installed game or personal save. Recognize the retained profile layout while preserving the existing collision checks for application files. [Install admission](../src/installer.cpp#L396) · [Uninstall cleanup](../src/installer.cpp#L499)

### 7. Medium — Reading at the current file position can return premature end-of-file

On a synchronous handle, both a null byte-offset pointer and `FILE_USE_FILE_POINTER_POSITION` (`-2`) request a read at the current position. The binding treats every supplied value as an unsigned absolute offset. Reading the first two bytes of the real `DEFAULT.XBE` with a null pointer produced `58 42`. Requesting the next two with `-2` returned `0xC0000011` and zero bytes. A second null-pointer read returned the expected `45 48`. The title imports `NtReadFile` at `0x0014BB6C`. The write binding also lacks the `-2` case on a normal writable handle, although only the read was exercised. Decode special offsets before the range check. [Read path](../src/xbox/boot.cpp#L1933) · [Write path](../src/xbox/boot.cpp#L1965) · [Microsoft synchronous read contract](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdm/nf-wdm-zwreadfile) · [Xbox offset forwarding in Cxbx](https://github.com/Cxbx-Reloaded/Cxbx-Reloaded/blob/master/src/core/kernel/exports/EmuKrnlNt.cpp#L1992-L2002)

### 8. Medium — Writable volumes always report their entire capacity as free

The volume-size query returns the same constant for total and available allocation units on writable volumes. On a fresh simulated data volume, writing the first four bytes of a previously empty file left available units at 313,280. The verified XBE calls this service at `0x00012606`, `0x0001373B` and `0x00014075`. A game checking space before saving sees an incorrect answer. Derive available units from occupied clusters and the capacity the storage implementation can actually provide. [Volume query](../src/xbox/boot.cpp#L1777) · [Size information fields](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-fscc/e13e068c-e3a7-4dd4-94fd-3892b492e6e7)

### 9. Medium — Texture border samples discard the Xbox border color

At `0x001168A9` the XBE emits the per-stage `0x1B24` border-color command and copies the caller's color into its payload. The GPU translation copies address mode, filter and LOD into the draw state, omitting that color. D3D11 border addressing is selected, but `BorderColor` remains zero in the sampler descriptor. A draw requesting another border color therefore samples transparent black outside the texture. Preserve the color per stage and include it when identifying and creating samplers. The source and executable establish the discrepancy. Its visibility in a particular scene remains unmeasured. [State capture](../src/xbox/gpu.cpp#L344) · [Sampler creation](../src/xbox/render.cpp#L1487) · [NV2A method definition](https://github.com/xemu-project/xemu/blob/master/hw/xbox/nv2a/nv2a_regs.h#L1233) · [D3D11 sampler contract](https://learn.microsoft.com/en-us/windows/win32/api/d3d11/ns-d3d11-d3d11_sampler_desc)

### 10. Medium — A damaged menu text table can be read outside its data

The options overlay validates the total sizes in `TEXT.TX` but forms a span for a selected record before checking its two offsets. A record whose end precedes its start or exceeds the text data violates the span's bounds. The later checks in `clone` come too late. Player media validation verifies the executable, so a damaged asset with a valid executable can reach this path. Validate each selected record's range before taking the span and use the existing fallback when it is invalid. All 195 matching text tables on the supplied disc extended successfully with their own fonts. The damaged-input finding comes from source inspection. [Record construction](../src/xbox/recomp_options.cpp#L790) · [Disc asset loading](../src/xbox/boot.cpp#L1319) · [Player media validation](../src/xbox/settings.cpp#L154)

### 11. Medium — Unused vertices can change widescreen placement of an indexed draw

For indexed geometry, the GPU passes the full range from minimum to maximum index to `spans_width`. The width check examines every vertex in that interval. Unreferenced vertices at the screen edges can make an interior shape appear full-width and bypass its horizontal adjustment. Conversely, a sparse index range exceeding 64 vertices bypasses the check even for a small draw. Determine the extent from the actual index list. This follows from the draw path. A specific affected retail scene has yet to be identified. [Indexed draw range](../src/xbox/gpu.cpp#L729) · [Width calculation](../src/xbox/gpu.cpp#L382) · [Widescreen placement decision](../src/xbox/gpu.cpp#L424)

### 12. Medium — Per-frame CPU percentiles are too coarse to diagnose the 360 FPS target on this host

The recorder differences `GetThreadTimes` totals between frames. In the 60-frame menu run, 57 samples reported 0 ms and three reported 15.625 ms. Every frame recorded at least 2,217,276 game-thread cycles. The CPU median of 0 ms and p99 of 15.625 ms obscure the work inside a 2.778 ms frame budget. Report accounting-based CPU time over a longer interval and retain the separate cycle measurements, or use a validated source of finer-grained on-CPU intervals. The wall-clock frame measurements below are independent of this defect. [CPU sampling](../src/xbox/play_diagnostics.cpp#L27) · [Reported percentiles](../src/xbox/play_diagnostics.cpp#L348) · [Windows thread counters](https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-getthreadtimes)

## Disc and execution evidence

| Check | Result |
| --- | --- |
| Read-only XISO directory walk | Image size 3,573,284,864 bytes. Counted 5,473 files and 806 directories including the root. Declared file sizes total 3,564,752,982 bytes. |
| Executable identity | `default.xbe` starts at image offset `0x85000`. Its 1,486,848 bytes hash to `6B2451C01E2432BAB5E3AA0C9DFE2EB03F842C67F1417CBA158DD7A5C4AED75B`. Title ID `0x5451000E`, certificate version 2, entry `0x00011C5C`. |
| Bindings and loadable code | Matched 13 section descriptors, 112 kernel import ordinals and 42 platform binding instruction prefixes to the XBE. Matched both record and object hashes for all 19 registered boot-module records against their locations on disc. |
| Flat recompiler | Freshly generated and compiled the three bytes `B0 01 C3` verified at `0x00011120`. The native execution preserved upper EAX bits, restored ESP and returned to `0x00ABCDEF`. |
| CPU state and digests | A separate native Windows x64 probe preserved an x87 stack value through a host service and a guest exit/re-entry, and restored independent host and guest MXCSR settings. All 48 SHA-1 results matched .NET across 16 input lengths and three chunk sizes, including padding and block boundaries. |
| English, French and German startup | Each offline boot reached requested address `0x000115D0` at 16,623 checkpoints. The menu-table check separately loaded and extended all 195 matching original `TEXT.TX` files and their font resources. |
| Audio | `check-dialogue` passed for `STREAM\EN\GLOBAL\HEROES\SCO506EN.XB` with one and two free packet slots. Each schedule consumed 22,284 bytes in 20 packets, including the final 396 bytes. It remained pending at output frame 43,119 and completed at 43,120 at 48 kHz. |
| Enhanced rendering | A separate menu run completed at 1280 × 960 internal resolution with 2× MSAA, FXAA, 4× anisotropy and HUD upscaling enabled. This checks that the settings run together. Image parity requires a matched reference. |

The audit used the existing Windows release executables and generated batch report. The service and pipeline probes linked the current release components and used a scratch translation unit exposing the existing service methods. The executable and the listed disc resources were checked with bounded reads. The full-image checksum and whole-game generation were not repeated. The recorded disc identity and the inputs for reproducing the targeted comparisons are in the project manifests. [Supported executable](supported_target.json) · [Disc inventory](disc_summary.json) · [Platform bindings](platform-bindings.tsv) · [Boot modules](boot_modules.json)

## Windows performance observations

Windows 11 Pro build 26200, Ryzen 5 5600X, GeForce RTX 5060 Ti. Each row covers 60 measured presentations with a 360 Hz cap, VSync off, 640 × 480 internal resolution, an 854 × 480 widescreen window, 1× scaling and no rendering enhancements. Each run used a separate profile. GPU values are the median timestamp span of submitted commands over the 59 frames with complete GPU timings. Peak memory is the process-lifetime peak working set. The movie row measures video overlay presentations.

| Benchmark scene | Presents/s | Frame median, ms | Frame p99, ms | GPU span median, ms | Guest flips / engine updates | Peak memory, MiB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Movie | 29.97 | 33.368 | 50.033 | 0.077 | 0 / 0 | 161.1 |
| Menu | 360.02 | 2.777 | 3.889 | 2.762 | 60 / 60 | 184.8 |
| Library | 360.42 | 2.782 | 4.132 | 2.701 | 60 / 60 | 216.8 |
| Walk | 288.27 | 3.332 | 8.510 | 3.314 | 60 / 60 | 217.3 |
| Ghost approach | 211.21 | 4.656 | 5.662 | 4.734 | 60 / 60 | 225.6 |

Walking and approaching the ghost missed the throughput target during these windows. All four interactive scenes had p99 frame times above 2.778 ms. The Ghost script checks for the `medghostlevelone` module and navigates to the encounter. It does not establish a completed Tome of Doom capture. To repeat a row, run `tools/Benchmark.ps1 -Scene Walk -RefreshRate 360 -Frames 60` from the repository root, substituting `Movie`, `Menu`, `Library` or `Ghost` as needed. [Scene inputs and checks](../tools/Benchmark.ps1)

## Source coverage

All 33 C++ translation units were analyzed with clang-tidy 23.1.6 using their Windows release compile commands. The checks covered Clang's core and C++ analyzers, dead stores, use after move, dangling handles and narrowing conversions. All 33 completed. The 63 narrowing warnings and one dead-store warning were reviewed separately from the findings. The inventory below includes the 34 headers, five configured header templates and the assembly source. Basenames after the first two rows are under `src/xbox/`.

| Area | Source files | What was checked |
| --- | --- | --- |
| Installation and launch | `installer.cpp`, `play.cpp` | Destination checks, ownership, retained data, media selection and player launch. |
| CLI and flat recompilation | `recompile.cpp`, `analysis_map.h`, `native_cpu.h` | Instruction/map boundaries, register widths, stack, control transfer and the generated native example. |
| File and disc access | `file.cpp`, `file.h`, `disc.cpp`, `disc.h`, `sha1.h` | Bounded reads, directory traversal, file offsets, digest handling and disc identity. |
| XBE and generated metadata | `xbe.cpp`, `xbe.h`, `target.h.in`, `kernel_names.h.in`, `kernel_imports.h`, `platform_bindings.h.in`, `boot_modules.h.in`, `boot_recovery.h.in` | Section placement and preload lifecycle, imports, configured constants, binding prefixes, module hashes and recovery table use. |
| Generation and control flow | `batch.cpp`, `batch.h`, `call_sources.cpp`, `call_sources.h`, `call_evidence.cpp`, `call_evidence.h`, `logic_exports.h`, `module_symbols.h` | Indirect-call evidence, module-relative symbols, runtime checks and the conditions behind the generated completion report. |
| CPU and lowering | `cpu.cpp`, `cpu.h`, `lower.cpp`, `lower.h`, `vertex_loop.cpp`, `floating.cpp`, `floating.h`, `cpu_floating.asm`, `unwind.h` | Memory and alias handling, native dispatch, integer and stack operations, x87 state, atomic helpers, loop specialization and unwind interfaces. |
| Kernel and services | `boot.cpp`, `boot.h`, `guest_allocator.h` | Startup, guest allocation, section management, filesystem and writable-volume semantics, process-local service probes. |
| Audio | `audio.cpp`, `audio.h`, `audio_effects.cpp`, `audio_effects.h`, `guest_audio.cpp`, `guest_audio.h`, `stream_check.cpp` | Voice and packet lifecycle, mixing/effects interfaces, guest completion and the disc-backed dialogue diagnostic. |
| Graphics and display | `gpu.cpp`, `gpu.h`, `guest_graphics.cpp`, `guest_graphics.h`, `render.cpp`, `render.h`, `movie_filter.cpp`, `movie_filter.h` | Guest draws, indices, sampler state, pipelines, display geometry and movie overlay presentation. |
| Shader generation and storage | `vertex_program.cpp`, `vertex_program.h`, `shaders.cpp`, `shaders.h`, `shader_compiler.cpp`, `shader_bank.cpp` | GPU-program translation, shader selection, compiled resource loading, cache use and D3D11 submission. |
| Optional HUD processing | `interface_upscaler.cpp`, `interface_upscaler.h`, `upscaler_model.cpp`, `upscaler_model.h` | Model loading, D3D11 processing resources and the enabled-settings menu run. |
| Settings, input and diagnostics | `settings.cpp`, `settings.h`, `settings_menu.cpp`, `settings_menu.h`, `recomp_options.cpp`, `recomp_options.h`, `play_window.cpp`, `play_window.h`, `play_diagnostics.cpp`, `play_diagnostics.h` | Media validation, translated text overlays, settings, input and window integration, frame accounting and emitted measurements. |

## Verification limits

These runs establish specific behavior on Windows x64. Full campaign and puzzle progression, character switching, a completed ghost capture, minigames, save/reload equivalence, end-to-end localized gameplay, cold/warm loading times and sustained performance remain unverified by this audit. There was no matched original-Xbox frame or audio comparison. The CMake configuration for generated assembly currently requires Windows and a 64-bit host, and the player consumes a Win32 window handle. Native Linux, Intel macOS and Apple Silicon execution, including Apple Silicon floating-point equivalence, remain open. [Build constraint](../CMakeLists.txt#L110) · [Window backend](../src/xbox/play_window.cpp#L76) · [Project acceptance requirements](../DESIGN.txt)
