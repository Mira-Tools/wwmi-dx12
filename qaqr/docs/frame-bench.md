# The frame bench

`qaqr/tests/frame_bench.ps1` times the add-on without the game: a real ReShade loads it into a small D3D12 program on WARP, with the WWMI core and mods the bench writes itself. No window appears on the desktop, and nothing of the user's is read.

```powershell
$env:RESHADE64_DLL = '<a ReShade64.dll with full add-on support>'
$env:WWMI_PACKAGE  = '<WWMI folder of WWMI-Package>'
pwsh qaqr/tests/frame_bench.ps1 -Addon none,before.addon64,after.addon64 -Rounds 5
```

The add-ons run in turn, round after round, so a busy minute hits all of them. `after.addon64+modules` has settings files for the camera and the stage, which are off without one, and `after.addon64+bare` turns off what is on without one (match counts, sounds, videos). The bench makes no sound: the warning tone of the engine is off in its `d3dx.ini`, and `Beep` does nothing. The table gives the median of each figure over the rounds and half its spread. `none` is ReShade without an add-on.

## What a frame does

* Four threads record 2400 scene draws with their descriptor copies, root constant buffers, vertex and index buffers and 160 pipelines. No mod touches them: this is what the add-on costs the whole game.
* One thread records three characters, six parts each, in five passes (shadow, two depth passes, base pass, outline). Each has a mod in WWMI's merged-skeleton form, with its textures replaced and half of every part behind a toggle.
* One thread records 200 dispatches, one 150 interface draws on the back buffer.
* 24 buffers with a view each are made and destroyed.
* 40 more mods belong to characters that never appear.
* WWMI's version, which it writes on the screen for half a minute after a start, is taken out of the staged copy: the bench stands for the hours after that.

`-BenchArgs '--char-threads 3'` records the characters' five passes on three threads, each pass in a list of its own, as the game does with its parallel lists. The picture is the same. `--characters 0` is a frame with nobody on the screen.

## Figures

| | |
|---|---|
| `scene_draw_ns` | one unmodded draw with its bindings |
| `char_draw_ns` | one modded draw: skeleton merge, two or more draws of the mod, textures |
| `dispatch_ns`, `ui_draw_ns` | one dispatch, one interface draw |
| `churn_op_ns` | one buffer made, viewed and destroyed |
| `execute_ns`, `present_ns` | the submission, the present with the `[Present]` lists |
| `scene_draw_wall_ns`, `char_draw_wall_ns` | as `scene_draw_ns` and `char_draw_ns`, waits for locks and for a core included |
| `frame_cpu_ms` | the whole frame by the clock |
| `private_mb`, `working_mb` | the process's memory; on WARP this includes what would be video memory |
| `load_ms`, `reload_ms` | with `-Library` only: the present in which the scripts are loaded for the first time, and the one that loads them again after F10 |

All but the walls, `frame_cpu_ms`, the memory and the loads count the processor cycles of the recording thread, so other programs taking the core do not count. On a processor with two kinds of cores the bench keeps to the fast ones. Compare only runs from the same call.

The `pictures` line has a hash of the characters' target after the last frame. Two builds that draw the same have the same hash, if the frame counts are the same.

`-Library <folder>` loads the scripts in that folder as well and has them loaded again twice. The engine's `qaqr/bench/gen.exe` writes a library of any size in the shape of the public templates; its `Mods` folder is what this takes. The memory is that after three loads then.

`-Sample <prefix>` writes a sampling profile per kind of work instead: by function of the add-on, alone and with what it called, by object file, which function of the add-on a system call, a lock or an allocation came from, and the whole as a call tree. It reads the `.map` beside the add-on. With a `.pdb` there as well it has the lines of the source too (build with `_CL_=/Z7` and `_LINK_=/DEBUG:FULL /OPT:REF /OPT:ICF` in the environment; the code stays the same). A thread is stopped for every sample, which makes what is called often look a little dearer than it is. With `-BenchArgs --sample-loads` only the presents are sampled, from the first frame on, which shows a load.

`-Memory <prefix>` writes what the process holds at the end instead: the blocks of the heap by who asked for them, the resources and heaps of Direct3D 12 by type and by who made them, and the private memory by the size of its regions. Counting costs memory itself, so compare these files with each other and not with `private_mb` of a plain run. `none` is the process without the add-on. `-BenchArgs` passes options on, see the `Options` struct in `frame_bench.cpp`.

## Not covered

Shape keys through the game's two compute shaders, RabbitFX and ShaderRegex: they start from shaders of the game, known by their hash.

WARP does in the present and at each submission what a card does by itself, and the add-on's own list costs accordingly: of a present with nobody on the screen, two fifths of the add-on's share are that list, on the driver of a card 10 microseconds. `-BenchArgs '--gpu'` records for the card instead. Look at it once for anything that depends on addresses, as drivers lay small buffers side by side where WARP gives each 64 KB. Its frames are short, and now and then the mods come in only after several hundred of them: a `char_draw_ns` of 3 microseconds is such a run.
