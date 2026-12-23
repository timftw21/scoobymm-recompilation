<p align="center">
  <img src="resources/scoobymm.png" alt="Scooby-Doo! Mystery Mayhem project icon" width="128">
</p>

<h1 align="center">Scooby-Doo! Mystery Mayhem — Static Recompilation</h1>

<p align="center">
  <em>From the creator of the <a href="https://github.com/timftw21/burnout2-recompilation">Burnout 2</a> and <a href="https://github.com/timftw21/smbd-recompilation">Super Monkey Ball Deluxe</a> recompilations.</em>
</p>

An unofficial native version of the original Xbox game for Windows x64 and Linux x86-64 (including the Steam Deck), built around accurate gameplay, original presentation, and enhancements. This fan project is independent of THQ and Warner Bros. You must provide your own Xbox game disc image. Original game files are not distributed here.

**[Download 1.0.0 for Windows or Linux](https://github.com/timftw21/scoobymm-recompilation/releases/tag/v1.0.0)** · [Installation instructions](#getting-started) · [Updating and backing up saves](#saves-and-updates)

Playtests have reached Episode 2. Later episodes and minigames have had limited testing. Linux testing has used software Vulkan rendering so far. Testing on Steam Deck and physical Linux GPUs is still pending. macOS is a planned target.

## AI disclosure

AI coding assistants, including Anthropic Claude, have assisted with development and research. We check changes with native diagnostics, scripted gameplay, and rendering comparisons. These checks cover specific scenes and features.

## Screenshots

| Main Menu | Library Exploration |
| :---: | :---: |
| [<img src="resources/screenshots/main-menu-green-ghost.jpg" alt="Main menu with Start a New Game selected beside a glowing green ghost" width="400">](resources/screenshots/main-menu-green-ghost.jpg) | [<img src="resources/screenshots/library-entrance.jpg" alt="Shaggy facing a blue ghost in the library entrance hall" width="400">](resources/screenshots/library-entrance.jpg) |
| **Ghost Capture** | **Riverside Encounter** |
| [<img src="resources/screenshots/ghost-capture.jpg" alt="Shaggy and Scooby using the Tome of Doom to catch a blue ghost" width="400">](resources/screenshots/ghost-capture.jpg) | [<img src="resources/screenshots/riverside.jpg" alt="Shaggy and Scooby on a riverside path with glowing skulls behind them" width="400">](resources/screenshots/riverside.jpg) |

## Current status

### Changes in 1.0.0

- **16:10 support.** Choose **Recomp Options → Display → Aspect Ratio** and move one step right from 16:9. New Steam Deck installations use 16:10 automatically. Updates keep your current setting.
- **High refresh rates.** Pickups now spin at the same speed at 30 and 120 Hz. Camera movement, ghost hovering, meters, puzzles and vehicles also have timing fixes. See the [measurements and remaining limits](knowledge/source-correctness-audit-2026-12-23.md#checks).
- **Saves and startup.** The game retries failed saves and warns you if it cannot write them. An interrupted Windows session or installation no longer leaves an empty lock file that blocks the next start.
- **Audio and graphics.** The mixer uses the Xbox's original volume headroom to reduce clipping. The game can start without an audio device. Widescreen distortion effects now sample the correct part of the picture, and windows can exceed 4,096 pixels on either axis.
- **Faster builds.** The generator verifies 7,348 executable functions and shares identical routines across 1,223 disc modules. A Windows Release rebuild took 8 minutes 12 seconds, down from about 36 minutes, using three workers on a Ryzen 5 5600X with warm audio and shader caches.

Changes in earlier releases are in the [release notes](https://github.com/timftw21/scoobymm-recompilation/releases).

### Known issues

- The Windows installer is unsigned. SmartScreen or antivirus software may display a warning. The release includes a SHA-256 checksum for each download.
- Some ghost movements still depend on the frame rate. If an encounter behaves unexpectedly, try **30 Hz** in **Recomp Options → Display**.
- Some frames during the first ghost encounter still take longer than the 360 FPS target of 2.78 ms. Later episodes, minigames and all three language modes need more testing.

### What works

- Startup, opening movies, and the main menus.
- Exploring levels, ghost encounters, and progression into Episode 2 in playtests.
- Keyboard and gamepad input with rumble, pause/resume, and native audio playback, including the Xbox's environmental audio effects.
- Creating and reopening game saves.
- Saved display, refresh-rate, audio, and game-file settings.
- Keyboard and controller remapping.
- Original 4:3, widescreen 16:9 and 16:10, and ultrawide 21:9 options with edge-anchored HUD; 1×–6× internal resolution, MSAA up to 8×, FXAA, anisotropic filtering up to 16×, and AI-upscaled HUD and menu artwork.
- Refresh limits above the original 30 Hz, including custom rates and Unlimited, with the game clock following real time.
- Frame captures and CPU/GPU performance reports.

### What still needs work

- Testing every episode, Tome of Doom capture, minigame, cutscene, and language mode.
- Wider visual, audio, and gameplay comparisons against the original Xbox release.
- Sustained 360 Hz performance. Selecting a refresh rate does not guarantee the hardware can reach it.
- Testing the Linux build on real graphics hardware and the Steam Deck, and the macOS port.

## Getting started

### Windows x64

You need a Direct3D 11-capable graphics card and an XISO image of the **Xbox release of Scooby-Doo! Mystery Mayhem (USA, Europe) (En,Fr,De)**. A full raw-disc dump must first be converted to XISO, for example with extract-xiso. The executable is checked against [the supported-target registry](knowledge/supported_target.json).

**[Download the 1.0.0 Windows installer](https://github.com/timftw21/scoobymm-recompilation/releases/download/v1.0.0/scoobymm-1.0.0-windows-x64-setup.exe)** · [Release notes and SHA-256 checksum](https://github.com/timftw21/scoobymm-recompilation/releases/tag/v1.0.0)

1. Run the installer and select your Xbox XISO image.
2. Choose an installation folder. You can keep a copy of the image with the game and create a desktop shortcut.
3. Choose **Install**. The progress panel shows verification, extraction, and copying as they happen.
4. Choose **Play game**, or launch it later from the Start menu or desktop shortcut.

The installer supplies the compiled game and runtime libraries. It checks your image and prepares the game files automatically. If you leave the image in its original location, keep it available while playing. The default installation is in `%LOCALAPPDATA%\Programs\Scooby-Doo! Mystery Mayhem`.

### Linux x86-64 and Steam Deck

**[Download the 1.0.0 Linux AppImage](https://github.com/timftw21/scoobymm-recompilation/releases/download/v1.0.0/scoobymm-1.0.0-linux-x86_64.AppImage)** · [Release notes and SHA-256 checksum](https://github.com/timftw21/scoobymm-recompilation/releases/tag/v1.0.0)

The AppImage runs the game natively on DXVK Native over Vulkan; Wine and Proton are not used. You need a Vulkan driver (Mesa RADV or ANV, or NVIDIA), glibc 2.38 or newer, OpenSSL 3, and an X11 or Wayland session, which SteamOS 3.6 and later provide. SDL3 and DXVK Native are inside the AppImage. The game needs an XISO image of the same supported release as on Windows.

1. Make the AppImage executable: `chmod +x scoobymm-1.0.0-linux-x86_64.AppImage`.
2. Import your disc once: `./scoobymm-1.0.0-linux-x86_64.AppImage --import-disc /path/to/disc.xiso`. This checks the image against [the supported-target registry](knowledge/supported_target.json), extracts the verified `default.xbe` into the data folder and records both in `settings.cfg`. Add `--copy-disc` to keep a copy of the image (about 3.6 GB) in the data folder, so the original can move. Instead of importing, you can put the `.iso` or `.xiso` file in the `local` folder of the data folder: the next start imports it.
3. Start the AppImage.

The data folder is `${XDG_DATA_HOME:-$HOME/.local/share}/scoobymm-recompilation`, or the folder `SCOOBYMM_DATA_DIR` names. It holds `settings.cfg`, saves, `storage.key`, `hud-cache`, logs, captures and the `local` folder with the game files. **Back it up, including `storage.key`.** The AppImage itself is never written to.

**Steam Deck:** in Desktop Mode, import your disc as above (in Konsole), then in Steam choose **Add a Non-Steam Game**, browse to the AppImage and add it. Do not choose a compatibility tool, because the game is a native Linux program. In Game Mode it then starts straight into the game, without a mouse or file picker. On its first start on SteamOS (when no `settings.cfg` exists yet) the game fills the 1280 × 800 panel in 16:10 fullscreen and uses the display's own refresh rate with V-sync. Steam Input keeps the Guide button for itself, so press **Back** and **Start** together to open the settings window.

### Building from source

Install these build prerequisites:

- Visual Studio 2026 C++ build tools and the Windows SDK, including MASM.
- LLVM 22.1 or newer, including `clang-cl`, LLD, and `llvm-rc`.
- CMake 3.24 or newer, Ninja, Git, PowerShell 7 or newer, and Rust with Cargo for the audio processor.

Generation also needs `data/local/default.xbe` from your disc and Ghidra 12.1 analysis maps of it in `data/local/analysis`. The Ghidra export is not yet scripted in this repository, so a fresh clone cannot produce those maps by itself. The installer is the supported way to play.

With those files in place, run from a Visual Studio x64 Developer PowerShell in the source folder:

```powershell
cmake -S . -B build/native-recompiler -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl
cmake --build build/native-recompiler --target native-recompiler --parallel 3
.\build\native-recompiler\native-recompiler.exe xbe data\local\default.xbe data\local\analysis build\generated --disc 'C:\Games\Scooby-Doo! Mystery Mayhem.xiso.iso'
cmake -S . -B build/xbe-release -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -DCMAKE_RC_COMPILER=llvm-rc -DXBOX_GENERATED_SOURCE=build/generated
cmake --build build/xbe-release --target scoobymm --parallel 3
.\Play.cmd
```

Replace the example disc path with your own. When updating an existing build, rerun the `xbe` step in a fresh output directory and point `XBOX_GENERATED_SOURCE` at it to pick up the new generator. Strict generation verifies the executable, its indirect calls and jumps, and the disc modules. Check `batch.json` for `complete`, `per_site_targets_verified` and `disc_modules_verified`. An unresolved transfer produces a report with the instruction address and bytes and returns exit code 3. Python is not required. In **Game Files**, select your disc image and `data/local/default.xbe`, validate the files, then choose **Play**. `tools\Package.ps1` builds the Windows installer from `build/xbe-release`.

### Building on Linux x86-64

The Linux build needs Clang and LLD (version 19 was used), CMake 3.24 or newer, Ninja, Git, pkg-config, the OpenSSL development headers, Perl with its core `JSON::PP` module, `glslang`, `patch`, `flex`, `bison`, `make`, `curl`, `tar`, `xz`, and Rust 1.99 or newer (from rustup) for the audio processor. CMake downloads SDL3, DXVK Native, Dear ImGui and the HLSL compiler (vkd3d-shader) at pinned checksums and builds them, so neither Python nor Wine is needed. It uses the same `data/local/default.xbe` and `data/local/analysis` as the Windows build. The repository's scripts do not have the executable bit, so run them with `bash`:

```sh
bash Build.sh --disc 'DISC.xiso.iso'
bash tools/Package.sh --skip-build
```

`Build.sh` runs the same strict verification as the Windows build and builds `build/linux/scoobymm`. It regenerates the native code when the generator, executable, maps or disc change. Use `--local DIR` to select another folder with `default.xbe` and `analysis/`. `SCOOBYMM_BUILD_WORKERS` (1 to 3) and `SCOOBYMM_BUILD_DIRECTORY` override the worker count and build folder. `tools/Package.sh` writes `build/release/scoobymm-1.0.0-linux-x86_64.AppImage` and its `.sha256` file. By default it runs `Build.sh` first and passes along `--local` and `--disc`. It also needs `mksquashfs` with zstd (squashfs-tools), binutils, and `curl`, which fetches the pinned AppImage runtime and checks its SHA-256. The unstripped `scoobymm` stays in the build folder for debugging. `tools/Benchmark.sh` is the Linux counterpart of `tools\Benchmark.ps1`.

## Game settings

Display, enhancement, and audio settings are in **Recomp Options** on the game's title and pause menus:

- **Display:** Fullscreen, aspect ratio (4:3, 16:9, 16:10 or 21:9), V-sync, and a frame-rate limit up to 480 Hz or unlimited. The wider shapes show more of the scene at the sides and keep the HUD at the screen edges. The pause menu stays 4:3. Episode movies use the widescreen space by trimming their encoded black bars. Full-frame movies keep their original composition. A soft, dark blur from the same shot fills any space at the sides, and a cubic filter sharpens enlarged movie frames. Before enlargement, the player softens compression seams and faint speckles. It also stabilizes stationary details that briefly shift by a pixel in the encoded movie. 21:9 is the 64:27 shape of 2560 × 1080 displays. On 3440 × 1440 it leaves 13-pixel bars at each side. At 21:9 the game scene is horizontally softer at the same internal resolution.
- **Enhancements:** 1×–6× internal resolution, supported MSAA levels, FXAA, and anisotropic filtering up to 16×. **Upscaled HUD** sharpens HUD, menu and title artwork with the Real-ESRGAN AI upscaler on your GPU at 2× internal resolution and above. New artwork is filtered as soon as it appears. The game blends in a light AI refinement while preserving the original transparency, and reuses finished artwork from the disk cache. **Skip intro movies** starts the next session at the title screen. The defaults reproduce the original Xbox game.
- **Audio:** Master volume, mute, and mute when the window loses focus.

Press **Esc**, the controller **Guide** button, or **Back** and **Start** together to open or close the recompilation's settings window. Preferences save automatically.

- **Game Files:** Select and validate the XISO and executable.
- **General:** Set a custom frame-rate limit up to 1000 Hz, and toggle the frame-rate display.
- **Controls:** Rebind each Xbox control to a key and a controller input.
- **Diagnostics:** Capture a frame or record performance. Both are saved in `build/captures`, or in the data folder's `captures` with the AppImage.

Use **Restore defaults** to reset everything except the game files. During play, **Restart game** starts the game again from its opening and **Exit game** closes it; both ask first, because progress since your last save is lost.

Higher refresh limits draw and update the game more often. The game clock follows real time. The original 30 Hz setting gives the closest match for effects that still depend on the update rate.

## Controls

Connected gamepads map directly to the Xbox controller by default. The **Black** and **White** buttons are on the right and left bumpers. To change a binding, open **Controls** in the settings window, select a keyboard or controller cell, and press the new input. A binding already in use swaps places. **Esc** cancels, and **Delete** or right-click clears a binding. **Reset controls** restores the defaults below.

| Xbox control | Default keyboard |
| --- | --- |
| Left stick | W / A / S / D |
| D-pad | Arrow keys |
| A / B / X / Y | Space / Left Shift / E / Q |
| Black / White | R / F |
| Left / right trigger | Z / C |
| Start | Enter |
| Back | Backspace |
| Left / right stick click | Left Ctrl / Right Ctrl |
| Open or close settings | Esc |
| Capture a frame | F8 |
| Start / save performance recording | F9 |

Game input is held neutral while settings are open. **F8**, **F9**, **Esc**, and **Guide** are reserved, and so is the **Back** and **Start** chord. To quit, choose **Exit game** in settings. The mouse pointer hides after three seconds without mouse activity during play.

## Saves and updates

Game saves, preferences, and the local storage identity are in `data/user` inside your installation or source folder. The Linux AppImage keeps them in its data folder instead (see above). **Back up that entire folder, including `storage.key`.** `data/user/hud-cache` keeps up to 512 MB of Upscaled HUD artwork so it is sharp from the first frame in later sessions. You can delete it at any time, and uninstalling removes it.

- **Windows** — Close the game and run the new installer. Choose the existing installation folder to keep your saves and preferences. To uninstall, use **Installed apps**. The uninstaller keeps saves, preferences, session reports and your original disc image. It removes any copy of the disc image made by the installer.
- **Linux and Steam Deck** — Close the game, replace the old AppImage and make the new one executable. If the filename changes, update any Steam shortcut that points to the old file. Keep the same data folder to reuse your disc import, saves and preferences.

## Development and credits

Game code is translated ahead of time into native C++23. Xbox services use native implementations; the game does not run a CPU interpreter. The game's loadable level modules are translated the same way. Analysis, rendering inspection, and diagnostics share the project's native core.

- [Burnout 2 recompilation](https://github.com/timftw21/burnout2-recompilation): Xbox CPU and C++ lowering foundations.
- [Super Monkey Ball Deluxe recompilation](https://github.com/timftw21/smbd-recompilation): XBE reader, offline boot, kernel services, NV2A renderer bridge, and the Windows installer.
- SDL3: windows, controllers, and audio.
- Dear ImGui: settings and diagnostic controls.
- DSP56300 emulator from the xemu project: the Xbox audio effects processor.
- Zydis and Ghidra: offline instruction analysis and generation.
- Direct3D 11 / HLSL: rendering on Windows, and on Linux through DXVK Native over Vulkan with vkd3d-shader compiling the HLSL ahead of time.
- XboxDev, xemu, and Cxbx-Reloaded: documented system and graphics behavior used as research references.

See [DESIGN.txt](DESIGN.txt), the [research notes](knowledge/), and [THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt) for requirements, evidence, and dependency notices. Disc images, extracted game assets, generated game sources, saves, and local diagnostics are intentionally excluded from this repository.

## License

Copyright (C) 2026 the Scooby-Doo! Mystery Mayhem recompilation contributors.

This project is free software: you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, either version 3 of the License, or (at your option) any later version. It is distributed WITHOUT ANY WARRANTY; see [LICENSE](LICENSE) for the full terms. Third-party components keep their own licenses, listed in [THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt).

The license covers this project's code only. It grants no rights to Scooby-Doo! Mystery Mayhem or its assets, which remain the property of their owners.
