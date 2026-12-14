# Source correctness audit, 13 December 2026

The audit covered all 83 files in `src/` at `f04f75f`. The initial fixes touched 22 source files. At that point, 314 indirect transfers still lacked individual target evidence, so the runtime checks below used the development build. The [follow-up investigation](indirect-transfers-2026-12-14.md) resolved those sites and verified a strict build.

## Evidence and scope

The read-only USA/Europe English, French and German XISO contains a 1,486,848-byte `default.xbe` at byte 544,768. Its SHA-256 is `6B2451C01E2432BAB5E3AA0C9DFE2EB03F842C67F1417CBA158DD7A5C4AED75B`. The extracted executable matched the disc and [registered target](supported_target.json), including title ID `0x5451000E`, certificate version 2 and entry point `0x00011C5C`. The checks used the project’s native verifiers, indexed instruction records and short reads at specific XBE offsets. The [XBE header reference](https://xboxdevwiki.net/Xbe) describes how the retail entry and import table are encoded.

Source review followed each subsystem across its callers. Clang-Tidy ran serially on all 35 Windows translation units with the project’s compile flags, project headers, Clang static analysis and selected bug-prone checks. The Linux-only host unit and System V assembly were compiled under Ubuntu 24.04 on WSL. The table lists filenames relative to `src/` in the first row and `src/xbox/` thereafter.

| Area | Files | Review focus |
| --- | --- | --- |
| Entry points and flat translation | `analysis_map.h`, `native_cpu.h`, `recompile.cpp`, `play.cpp`, `installer.cpp` | Map keys, instruction ranges, CLI parsing, paths, imports, update and uninstall ownership. |
| Disc and executable | `disc.cpp`, `disc.h`, `file.cpp`, `file.h`, `game_files.cpp`, `game_files.h`, `sha1.h`, `xbe.cpp`, `xbe.h`, `target.h.in` | Directory offsets, file bounds, hashes, staging and mapped XBE sections. |
| Generation and target evidence | `batch.cpp`, `batch.h`, `call_evidence.cpp`, `call_evidence.h`, `call_sources.cpp`, `call_sources.h`, `logic_exports.h`, `module_symbols.h`, `lower.cpp`, `lower.h`, `vertex_loop.cpp` | Target classification, relocation, call support, generated branches, arithmetic and optimized loops. |
| Guest CPU | `cpu.cpp`, `cpu.h`, `cpu_floating.asm`, `cpu_floating.S`, `floating.cpp`, `floating.h`, `unwind.h` | Address ranges, page permissions, memory aliases, x87 and SSE context, calling conventions and unwinding. |
| Kernel and platform | `boot.cpp`, `boot.h`, `boot_modules.h.in`, `boot_recovery.h.in`, `guest_allocator.h`, `kernel_imports.h`, `kernel_names.h.in`, `platform_bindings.h.in`, `nt_status.h`, `host.h`, `host_posix.cpp`, `host_windows.cpp` | Startup, scheduler, clocks, handles, save volumes, disc access, host locks and restart behavior. |
| Audio | `audio.cpp`, `audio.h`, `audio_effects.cpp`, `audio_effects.h`, `guest_audio.cpp`, `guest_audio.h`, `stream_check.cpp` | PCM and ADPCM boundaries, sample clocks, envelopes, stream completion, mix bins and DSP handoff. |
| GPU and display | `com_ptr.h`, `gpu.cpp`, `gpu.h`, `guest_graphics.cpp`, `guest_graphics.h`, `render.cpp`, `render.h`, `movie_filter.cpp`, `movie_filter.h`, `particle_timing.h` | Packet bounds, texture lifetimes, stream layout, render surfaces, scanouts, overlays and timing. |
| Shaders and artwork | `embedded.h`, `shader_bank.cpp`, `shader_compiler.cpp`, `shaders.cpp`, `shaders.h`, `vertex_program.cpp`, `vertex_program.h`, `interface_upscaler.cpp`, `interface_upscaler.h`, `upscaler_model.cpp`, `upscaler_model.h` | Token decoding, bytecode bounds, shader selection, model loading, work queues and cache persistence. |
| Settings, input and diagnostics | `play_window.cpp`, `play_window.h`, `settings.cpp`, `settings.h`, `settings_menu.cpp`, `settings_menu.h`, `recomp_options.cpp`, `recomp_options.h`, `play_diagnostics.cpp`, `play_diagnostics.h` | Input routing, controller remaps, settings round trips, guest option overlays, capture completion and measurement boundaries. |

## Findings and corrections

### Disc, setup and player files

- **Import cleanup could delete an unrelated file.** Before the change, placing a sentinel at `local/default.xbe.extracting` made the import fail and removed the sentinel. The new writer owns a temporary file only after [exclusive creation](https://en.cppreference.com/w/cpp/io/ios_base/openmode.html), preserves native path characters, checks close and publishes the finished file. The import also rejects a destination that aliases the source image and a settings file that would exceed the reader’s size limit. Collisions at `.copying`, `.extracting` and `.writing` each preserved the existing file. A Unicode-path import retained volume 37 and reproduced the XBE digest.
- **An update trusted paths that uninstall would reject.** Both operations now check the recorded files against the packaged files and the three known setup outputs. An unrecognized entry stops the operation before file replacement. The updater no longer removes arbitrary paths named by a prior manifest. A future release that drops a packaged file will need an explicit migration for that name. The temporary uninstaller cleanup keeps the filename alive and checks the embedded manifest as [resource data](https://learn.microsoft.com/en-us/windows/win32/api/libloaderapi/nf-libloaderapi-loadlibraryexw) before deleting a candidate.
- **Other writes had similar ownership problems.** Preferences and baked shaders preserve a pre-existing temporary file. Windows creates an exclusive lock, and Linux checks the locked inode against the name before removing it. The Linux check covers contention, replacement of a live pathname, stale empty locks and UTC conversion. See [CreateFileW](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-createfilew), [open](https://man7.org/linux/man-pages/man2/open.2.html) and [flock](https://man7.org/linux/man-pages/man2/flock.2.html).
- Silent setup, update and uninstall used isolated directories, the existing local setup payload, `--reference-disc` and `--no-register`. The checks retained a save sentinel, volume, unrelated HUD and temporary files. Setup rejected a mixed-case private path, an unknown entry and an unrelated uninstaller. An isolated temporary folder retained a lookalike filename and removed an actual stale setup copy.

### Guest execution and storage

| XBE evidence | Correction and check |
| --- | --- |
| Thunk `0x0014BB30` is ordinal 355. `0x00012B97` starts with `FF 35 30 BB 14 00`. | The title pushes a data pointer. Reserve a separate page for the 284-byte public-key object and disallow transfers through data imports. The end of the object no longer aliases the adjacent video-mode export. |
| Thunk `0x0014BBD8` is ordinal 357. `0x00016B29` and `0x00016B46` access the IDE object. `0x000C631C` loads its list at offset `0x28`. | Map an IDE data object and initialize both empty queue links to the list head. The native check inspected the pointers after loading this XBE. |
| `DSOUND` at `0x000D1B84` contains `0F B1 11`, followed by `75 FB`. | An unsuccessful memory [CMPXCHG](https://www.felixcloutier.com/x86/cmpxchg) must write back the old value. The fresh development output added that store at the verified instruction in `game.45.cpp`. |
| Calls at `0x00012696` and `0x00012759` use `0x0014BB28`, ordinal 190. | The [file-creation contract](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdm/nf-wdm-zwcreatefile) distinguishes reservation from EOF. Reserving 16,385 bytes consumed two 16 KiB clusters and left EOF at zero. An oversized overwrite left the data intact. Delete-on-close required delete access and kept the file through the first of two closes. |

The [nxdk export table](https://github.com/XboxDev/nxdk/blob/master/lib/xboxkrnl/xboxkrnl.exe.def) and [kernel structures](https://github.com/XboxDev/nxdk/blob/master/lib/xboxkrnl/xboxkrnl.h) identify the imported objects. The public-key page has no authenticated retail key bytes. The call through `0x00090EE0` to ordinal 344 remains unbound. These changes establish the address and storage of the objects, without supplying a signature verifier or a complete IDE device.

- Timer deadlines use one clock sample. A queued waiter compares lock ownership with its own thread object even when the scheduler is running a different thread. A native probe checked expired, future and relative deadlines against the [timer semantics](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdm/nf-wdm-kesettimer).
- Registering memory over an existing I/O range now fails in both registration orders. The check also accepted an exactly adjacent mapping. Address arithmetic computes the guest offset before forming a host pointer. The vertex loop optimizer defers to normal lowering when an instruction needs frame-time adjustment.
- Strict generation lowered all 6,683 functions across 295,350 mapped rows, verified the disc modules, indexed 66 XBR files and recorded 2,262 logic object instances with zero unresolved module calls. It exited 3 and emitted no game C++ files. Explicit `--allow-partial` emitted 1,290 C++ files and retained `complete=false` and `per_site_targets_verified=false`.

### Audio, rendering and input

- The mixer now wraps immediately when a block ends on a loop boundary. The write cursor wraps relative to the loop start. Empty terminal loops can no longer supply an invalid interpolation sample. A native PCM check used a loop starting at byte 18 with a length of 46, verified play and write positions of 18 and 36 at the wrap, and repeated with doubled pitch. It also checked that queued packets cannot be reinterpreted as a buffer or under an incompatible format.
- The disc dialogue check used `STREAM\EN\GLOBAL\HEROES\SCO506EN.XB`. Both the one-slot and two-slot schedules consumed 22,284 bytes in 20 packets. The final 396-byte packet was pending at output frame 43,119 and complete at 43,120, at 48 kHz.
- D3D11 checks compare the underlying color image for [copy](https://learn.microsoft.com/en-us/windows/win32/api/d3d11/nf-d3d11-id3d11devicecontext-copyresource) and [sampling](https://learn.microsoft.com/en-us/windows/win32/api/d3d11/nf-d3d11-id3d11devicecontext-pssetshaderresources) conflicts. A released texture fails validation. Sampler cache hits obey filter checks. Vertex upload capacity includes the current attributes and stream alignment.
- Releasing the final user of queued artwork cancels its work. The disk cache checks close errors, replaces rejected entries and prunes only renderer filenames with readable metadata. A 2× run submitted 4,188 draws and saved two HUD files. After truncating one scratch entry, the next run loaded one and rewrote one. A third run loaded both without recomputation.
- Back and Start now follow [queued button events](https://wiki.libsdl.org/SDL3/SDL_GamepadButtonEvent) in [poll order](https://wiki.libsdl.org/SDL3/SDL_PollEvent). Two presses arriving together can toggle settings only once. Renderer warnings are consumed after display applies the requested change. Automatic media discovery respects the selected settings location and scripted restart carries the hidden-window and frame-limit flags.
- An incomplete capture no longer reports a successful session or success notification. A recording cut short after three scanouts exited 3 with `capture_failed`. Two output arguments resolving to the same directory were rejected. Separate hidden, muted starts in English, French and German each produced 12 presentations, a frame capture and a five-scanout performance recording.

## Build and replay checks

The Windows x64 Release build linked the game, native tool and setup. The changed generated file was refreshed from the verified development output in the ignored build directory. Rebuilding the shared CPU header recompiled all 1,290 generated C++ files with at most three workers. After the rebuild, the offline tool mounted the XISO and reached the game entry breakpoint at `0x000115D0`. The three startup captures, dialogue schedules and HUD reload passed again. The strict run reproduced the same 314-site limit.

An isolated `--storage` run discovered the disc from its own settings, retained volume 39 and left the default settings file absent. A scripted restart at scanout 2 launched another hidden run that stopped at the requested eight frames. The short native probes were temporary. The source tree has no new test targets.

## Repeatable Windows samples

Windows x64, Ryzen 5 5600X, GeForce RTX 5060 Ti. The existing [benchmark script](../tools/Benchmark.ps1) drove the development build with 120 measured scanouts per scene, 1× internal scale at 640 × 480, 16∶9 output at 854 × 480, VSync off and an unlimited cap during measurement. The script navigates at a fixed rate and checks scene identity. The GPU column measures elapsed time between command timestamps, which can include CPU submission gaps.

| Scene | Presentations/s | Updates | Median ms | p99 ms | Mean game-thread CPU ms | Median GPU span ms | Peak working set MiB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Menu | 1374.83 | 120 | 0.662 | 1.294 | 0.521 | 0.639 | 181.5 |
| Library | 378.98 | 120 | 2.518 | 3.428 | 2.344 | 2.512 | 217.3 |
| Ghost approach | 196.06 | 120 | 5.017 | 6.595 | 4.948 | 5.029 | 224.4 |
| Movie | 29.97 | 0 | 33.367 | 50.061 | 33.073 | 0.209 | 163.5 |

Each sample presented 120 frames. The movie used overlays and no game flips. The other samples each had 120 flips. An earlier ghost measurement reached 181.01 presentations/s. Both ghost runs missed the 360 FPS target. These short samples preceded the final shared-header rebuild and establish that the scene scripts work, with no claim of sustained performance.

## Remaining verification

There is no original Xbox capture comparison in this audit. Full campaigns, every puzzle and minigame, a complete capture sequence, physical controller interaction, loading-time distributions, Linux graphics and audio playback, and macOS remain unverified. The language runs cover startup only. None of these checks establishes full Xbox parity.
