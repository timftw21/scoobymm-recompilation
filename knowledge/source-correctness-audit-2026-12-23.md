# Source correctness audit, 23 December 2026

The audit covered every file in `src/` at `51aab2a`. Six reviewers each read one subsystem in full and compared it with the disc, `default.xbe`, and public references. They reported 22 defects. All are corrected in the working tree, along with related faults found during the fixes. The disc and executable match the digests in the [previous audit](source-correctness-audit-2026-12-13.md).

## Findings and corrections

### Motion tied to the refresh rate

The engine updates once per displayed frame, but many object callbacks in the disc's logic modules advance by a constant that was authored for 30 updates per second. Four routines were already scaled. The `powerup` object in `level\EP3\L01\gen\EP3L01.xbr` was not: `_PowerUpFUNC_Spin` reloads 4° at `+0x47` on every update, so it turned at 480°/s at 120 Hz instead of 120°/s.

The table `frame_rules` in the [generator](../src/xbox/batch.cpp) now lists each site by function, offset and original bytes. A module that defines a listed function with other bytes stops generation. There are four treatments:

| Treatment | Used for |
| --- | --- |
| Scale the operand by 30 × elapsed seconds | Rotations, fades, hover phases, trail bike fuel, meters, cutscene bars, the hero's panic turn, the camera's speed limit |
| Convert a smoothing factor k to its elapsed-time equivalent | Camera height, position, field of view, wall offset and look-around, the pull of the Tome of Doom, friction of a thrown railing |
| Scale a bound on a squared distance twice | The test at `+0x523` that tells a hero he is being dragged |
| Run the code only on updates that hold an original 30 Hz frame | Counters and exact end tests: wandering and scared zombies, puzzle wheels and pipes, the weight puzzle, the falling rock, the cool meter, mine cart and trail bike speed control, the scoreboard exit |

A second reviewer checked every rule against the disassembly without the first reviewer's notes. That pass replaced a scaled meter with a gate because ±0.001 is too narrow for a scaled step, added two friction sites, added the squared bound, and stopped the 30 Hz phase from resetting when a callback skips an update.

### Guest execution and generation

| XBE evidence | Correction |
| --- | --- |
| `0xBD00E` and `0xBD015` load the tables at `0x16B37A` and `0x16B39A` before the jump at `0xC080D`. | The catalog listed only the sinh table, so cosh and tanh stopped with a rejected transfer. Generation now compares the listed tables with every table the code loads. |
| Nine words in named routine tables, such as `0x1521D8` → `0x80F30`, had no compiled code. | They were dropped without a report. They are now compiled, and an uncompiled word in a stored table fails strict generation. |
| FuncInfo `0x15CB88` has one try block with the handler `0x138EDC`. | The catalog said that no record had one. The block is verified word by word, and all exception handler thunks are compiled. The continuation after a catch is still rejected at `0xBAC86`, because the image contains no throw. |
| The USB driver registry at `0x1442B4` and ten completion routines were missing from the call at `0x1458A4` and `0x1445C1`. | The rows are corrected. Native input replaces this code. |
| New threads started with x87 control word `0x037F`. | The Xbox kernel uses `0x027F`, 53-bit precision. The main thread sets this itself at `0xBF85A`. The loader thread does not. |

Lowering was compared with the processor on 13,145 distinct instruction forms from the executable and 1,223 modules, 39.4 million runs, and on 5,688 straight-line code runs. The only difference was the choice of NaN payload in ADDPS and MULPS when both inputs are NaN.

### Storage and setup

- **A leftover `playtest.lock` stopped every later launch on Windows.** The lock was opened with `CREATE_NEW`, and a power cut leaves the file behind. An empty, unheld regular file is now taken over. Anything else at that name is refused and kept. Setup's `.setup-lock` had the same fault.
- **The save archive was renamed into place without a flush.** `MOVEFILE_WRITE_THROUGH` flushes only a move that is [performed as a copy and delete](https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-movefileexw). The pending file is now flushed first, and `storage.key` is published the same way.
- **One failed commit ended the session.** The game now retries, keeps the data in memory, shows a notice and tries again. A failure that lasts until exit is reported with a nonzero exit code. `session.json` counts them in `save_failures`.
- Setup crashed on Windows error text with accented letters. An interrupted import blocked later ones without saying why. Uninstall left its empty folder behind.

### Audio

DirectSound starts with one bit of headroom on mix bins 0 to 30 and none on bin 31 (`0xCF791`, written to the hardware by `0xD1E29`). The mixer applied none, so its output was 6 dB louder than the Xbox mix and each bin clipped at half the original level. xemu's [voice processor](https://github.com/xemu-project/xemu/blob/master/hw/xbox/mcpx/apu/vp/vp.c) applies the same shift. The game also stopped when no audio device could be opened. It now continues on SDL's silent driver, because the mixer's clock completes stream packets.

### Rendering, input and settings

- Windows wider or taller than 4,096 pixels stopped the game. The limit for windows and captures is now the 16,384 of D3D11.
- The screen distortion effect at `0x452C0` copies the display and addresses it with 4:3 positions (`0x4555F`). In 16:9 and 21:9 it sampled up to 70 and 120 pixels away. The coordinates now follow the narrowed picture, and the limit at `0x01EF56F8` follows the aspect ratio. `poltergeist` and `shockwave` use it.
- A key, mouse button or controller button held while settings opened or closed could be lost, stay pressed or activate a control.
- Captures kept the render target's alpha. A leftover temporary file blocked saving that piece of HUD artwork. Frame caps from 1 to 14 Hz were shown as unlimited. The Diagnostics page named the wrong folder for the AppImage. The title's message-box test read the wrong object. The shader cache ignored compiler updates. LIT returned 0 instead of infinity for a negative power.

## Checks

The Windows x64 Release build finished without warnings. The tool linked with it regenerated all 1,304 files byte for byte, with `complete`, `per_site_targets_verified` and `disc_modules_verified` true. It now closes 7,348 functions, up from 7,111. All changed files except the Windows-only ones also pass a compile-only check with clang 19 on Ubuntu 24.04.

Four captured frames replayed at three aspects and two scales under the D3D11 debug layer changed no pixel and produced no message. The dialogue stream completes at output frame 43,120 as before. Hidden starts in English, French and German, a copy of an existing save archive, and the lock, archive, import and setup cases above passed.

The camera and hero positions were read from guest RAM on every engine update along one library route: 1.8 seconds forward, a stop, then 1.0 second to the right. The table gives the camera's mean distance from the previous build's 30 Hz path in world units.

| Rate | Forward, before | Forward, after | Right, before | Right, after |
| --- | ---: | ---: | ---: | ---: |
| 30 Hz | reference | 0.000 | reference | 0.001 |
| 60 Hz | 0.088 | 0.032 | 0.096 | 0.042 |
| 120 Hz | 0.183 | 0.051 | 0.107 | 0.065 |
| 360 Hz, two runs | 0.245, 0.245 | 0.105, 0.106 | 0.158, 0.166 | 0.216, 0.183 |

At 360 Hz the second leg is no closer than before. Both builds start it about 0.13 units off, after the camera settles at a slightly different angle. The fear meter stopped exactly on both of its targets at 120 Hz, pickups turned at 120°/s at 30 and 120 Hz, and the ghost's hover stayed within ±0.15. The wall obstruction, stick orbit, railing, dragged hero, puzzle and vehicle rules were not reached on these routes.

Two alternating runs per build of the [benchmark script](../tools/Benchmark.ps1) used 60 measured scanouts, no cap, 640 × 480 internal and 854 × 480 output on a Ryzen 5 5600X and GeForce RTX 5060 Ti.

| Scene | Before, presentations/s | After, presentations/s | After, median ms | After, p99 ms |
| --- | ---: | ---: | ---: | ---: |
| Menu | 1766.6, 1754.4 | 1803.6, 1728.2 | 0.518, 0.515 | 1.060, 1.684 |
| Library | 468.3, 501.1 | 509.1, 502.7 | 1.812, 1.835 | 3.680, 2.924 |
| Walk | 448.3, 467.0 | 465.8, 464.8 | 1.961, 1.886 | 4.481, 5.514 |
| Ghost approach | 320.7, 317.9 | 321.7, 323.2 | 3.059, 2.986 | 3.780, 3.968 |
| Movie | 30.0, 30.2 | 30.0, 30.0 | 33.365, 33.366 | 50.066, 50.051 |

These short samples show no slowdown. The ghost approach remains below 360 FPS.

## Remaining limits

- Huge wisps (15 objects) jump to a random position on every update. The Tome's pull on a ghost corrects half of any excess per update. Both still depend on the refresh rate. Below 30 updates per second, gated code runs once per update.
- The distortion effect was exercised by running the original routine on library objects, not in one of its own levels. Most of the timing rules were checked by reading and simulation.
- The Linux game was not linked or run. No real power cut, full disk, missing audio device, physical controller or interactive Setup window was tested.
- There is no comparison with original Xbox recordings, and no full playthrough.
