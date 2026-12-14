# Indirect calls and jumps in the supported executable

Strict generation exited **0** without `--allow-partial`. The [initial audit](source-correctness-audit-2026-12-13.md) left 314 transfers with only a global address check. Comparing the two reports by instruction address accounts for all 314. None retained the global classification. The [generator](../src/xbox/batch.cpp) still fails strict verification on a global-only binding, an open callback slot or an unresolved dispatch.

## Inputs and reproduction

The native tool verified the read-only USA/Europe XISO against [the disc record](boot_modules.json) and compared its `default.xbe` to the local executable and [supported target](supported_target.json). The executable contains the English, French and German release, title ID `0x5451000E`, certificate version 2 and entry `0x00011C5C`. Addresses below use Xbox virtual addresses except where a module offset is specified. The [XBE layout reference](https://xboxdevwiki.net/Xbe) describes the section mapping.

| Input | SHA-256 |
| --- | --- |
| XISO | `17B0A027507AB82828D1CB63D3C30058B52EE6A95F833D8FA3BCF280CA69BE97` |
| `default.xbe` | `6B2451C01E2432BAB5E3AA0C9DFE2EB03F842C67F1417CBA158DD7A5C4AED75B` |

Use a fresh output directory and set `$iso` to the supported disc path. The local analysis maps are required.

```powershell
.\build\native-recompiler\native-recompiler.exe xbe data\local\default.xbe data\local\analysis build\generated --disc $iso
```

| Measure from `batch.json` | Before | After |
| --- | ---: | ---: |
| Mapped instruction rows | 295,350 | 295,350 |
| Recovered boot instructions | 23,973 | 23,973 |
| Other statically recovered instructions | 1,403 | 3,170 |
| Alternate entry points | 11 | 32 |
| Lowered and closed functions | 6,683 | 7,111 |
| Native instructions | 320,728 | 322,495 |
| Globally bounded transfers | 314 | 0 |

The final batch has no lowering issues and sets `complete`, `per_site_targets_verified` and `disc_modules_verified` to true. It emitted 1,290 C++ files. The disc pass indexed 66 XBR archives and 2,262 logic object instances, verified 298,196 module calls against their calling conventions and reported zero unresolved module calls.

## What changed at the original 314 addresses

| Binding in the report | Sites | How a destination is checked |
| --- | ---: | --- |
| `callback_source` | 171 | Decode the original value installed by an instruction, read a data word or table, or recover the stack argument at callers of a registration function. Require a compiled entry for every retained address. |
| `virtual_slot` | 89 | Trace the object table and slot. Accept only entries at the same offset in the executable's identified tables. This is a conservative set across types. |
| `exception_map` | 4 | Read unwind actions, filters, exception handlers and cleanup handlers separately from the executable's exception records. |
| `module_handler` | 3 | Match the active module, original registration function and relocated function offset. |
| `uninstalled_callback` | 47 | The supported image and platform services supply no handler. An attempted call raises a diagnostic with the instruction address and destination. |

The [callback catalog](../src/xbox/xbe_callbacks.h) records source instructions and data cells. The generator decodes their values from the verified image. The site records in `batch.json` show addresses, bytes, reasons and static target lists. The [lowerer](../src/xbox/lower.cpp) emits the checks. Disc callbacks use `module-exports.tsv` because their final addresses depend on where the game loads each object.

- At `0x20429`, the code loads the table at `[ECX+0x64]`, advances ECX by the same displacement and calls slot `+0x10`. At `0x35678`, the table and ECX both refer to `ESI+0x2C`. These patterns match the [x86 member calling convention](https://learn.microsoft.com/en-us/cpp/cpp/thiscall?view=msvc-170). The analysis also handles EBP as an object register and checks leaf functions for register writes before carrying a table pointer across a call.
- The [CRT startup convention](https://learn.microsoft.com/en-us/cpp/c-runtime-library/crt-initialization?view=msvc-170) explains the initializer arrays at `0x15D02C` and `0x15CED0`. The generator keeps initialization and termination separate. Other sources include the renderer's device at `0x16A4E8`, its standard methods installed at `0xA0700`, plugin registration parameters, sort comparators, movie streams, audio and USB completions.
- The 237 C++ frame references to `0xBACE6` lead to 401 distinct unwind actions at `0xBF435`. All inspected records use magic `0x19930520` and contain zero try blocks. The 43 scope-table references to `0xBB4B4` provide 17 filters at `0xBFB8F`, 17 exception handlers at `0xBFBCB` and 31 cleanup handlers at `0xBB056`. The [Microsoft exception handler reference](https://learn.microsoft.com/en-us/cpp/c-runtime-library/except-handler3?view=msvc-170) describes scope-table selection.
- The engine's `+0x10` method at `0x480E0` installs the message callback at receiver field `+0x24`. The disc pass found 1,421 object and handler pairs for `0x3D67C`. The [loader](../src/xbox/boot.cpp) checks the receiver's owner and the current module base. In `level\LOADER\gen\LOADER.xbr`, object `api_memcard` at byte 6,736 registers offsets `+0x14E4` and `+0x14C4` via `0x73E50` and `0x73E60`. These serve `0x228EA` and `0x22925` respectively.

Two older `module_callback` sites are outside the 314. At `0x3D5A6` and `0x3D723`, [native dispatch](../src/xbox/cpu.cpp) now also checks the exact slot returned by `0x3AA80`. It uses the receiver's index or the argument in EDI and checks the original unsigned bound. This permits a registered engine function as well as a module function.

## Why 47 sites have no installed destination

These results depend on this executable, disc and the current native services. The generator checks the relevant cells, decoded stores, setter callers or instruction bytes. These checks do not establish that an arbitrary modified driver or module could never install a callback.

| Sites | Evidence for the empty set |
| ---: | --- |
| 2 | Startup scans only the zero word at `0x15D05C` before `0x11938`. The sole heap creation at `0x12DE2` passes a zeroed parameter block, including the commit callback. |
| 15 | The formatted stream functions use zero-filled words `0x1EED3A0` and `0x1EED3A4`. Neither has a writer. The type 5 constructor at `0x64FF0` calls `0x64BE0`, which references the unimplemented-function message at `0x14CDA4`. |
| 9 | The custom stream sets its write method to zero at `0x64A76`. The image format list starts empty at `0xA4A8C` and its only other writer unlinks entries. Seven node hooks read empty fields in the definitions at `0x16A0B8`, `0x16A1C8` and `0x16AC60`. |
| 9 | There is no typed catch or C++ throw producer for the catch, object and forward-compatibility paths. The thread data allocated at `0xBF23E` has no translator or terminate hook installed. All five setjmp callers pass zero for the optional arguments. The new handler, previous top-level filter and fatal-exit hook are empty. |
| 1 | Both calls to `0xD752E` pass a null interrupt handler. The separate media packet completion at `0xD247B` has a real movie callback from `0xEB769`. |
| 7 | The fence, vertical blank, completion and swap fields have no nonzero store. The interrupt callback at `0x11F540` needs PGRAPH interrupt methods absent from the [native graphics service](../src/xbox/guest_graphics.cpp). The three shader assembly callers pass a null include handler. |
| 4 | Both [XID](https://xboxdevwiki.net/XID) type records have zero open, close and removal hooks. The isochronous completion at `0x14B49C` needs a request callback copied at `0x14B12C`. The linked class drivers supply none, and [native input initialization](platform-bindings.tsv) handles `0x145370`. |

## Runtime checks

Before generating the final code, a separate diagnostic build recorded 397 distinct pairs of caller and destination across 126 of the 314 sites during the Ghost route. Those included 32 virtual calls, 91 callback sources and all three module handler sites. All 346 observed pairs with fixed Xbox addresses matched the recovered sets. The remaining 51 pairs used relocated module addresses. The rebuilt player checks those addresses against the loaded objects. The trace supplied a cross-check only. Its observations did not populate the generator's target sets.

The Windows x64 Release build used clang-cl 23.1.6. A muted boot with the disc mounted reached game main at `0x000115D0` after 16,623 checkpoints. The existing [benchmark script](../tools/Benchmark.ps1) ran each route with `-Frames 60 -RefreshRate 0`, VSync off, 640 × 480 internal resolution and 854 × 480 output on a Ryzen 5 5600X and GeForce RTX 5060 Ti. All five routes reached their frame limits and passed their scene or overlay assertions. The GPU span includes time between command submissions.

| Route | Presentations | Game flips | Updates | Presentations/s | Median ms | p99 ms | Mean game CPU ms | Median GPU span ms | Peak working set MiB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Menu | 60 | 60 | 60 | 1269.58 | 0.635 | 5.446 | 0.781 | 0.621 | 181.1 |
| Library | 60 | 60 | 60 | 314.32 | 2.873 | 6.773 | 3.125 | 3.039 | 217.7 |
| Walk | 60 | 60 | 60 | 344.22 | 2.684 | 7.131 | 2.604 | 2.669 | 226.7 |
| Ghost | 60 | 60 | 60 | 211.61 | 4.594 | 5.789 | 3.906 | 4.618 | 232.5 |
| Movie | 60 | 0 | 0 | 29.97 | 33.367 | 50.046 | 33.333 | 0.384 | 163.7 |

These are short correctness runs. Library, Walk and the ghost approach fell below the 360 FPS target. The movie follows its own playback rate. The checks do not cover the full campaign, every minigame, actual exception unwinding, or Linux and macOS gameplay.

Both the standalone generator and the tool linked with the Release player produced byte-identical `batch.json` reports (SHA-256 `81757AD9FB3D66029D6615C84C12708B3C11E569467EE9D70DAC73C94F38FA12`). A separate strict run without the disc returned exit code 3, left the verification flags false and emitted zero C++ files.
