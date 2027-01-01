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

## Figures

| | |
|---|---|
| `scene_draw_ns` | one unmodded draw with its bindings |
| `char_draw_ns` | one modded draw: skeleton merge, two or more draws of the mod, textures |
| `dispatch_ns`, `ui_draw_ns` | one dispatch, one interface draw |
| `churn_op_ns` | one buffer made, viewed and destroyed |
| `execute_ns`, `present_ns` | the submission, the present with the `[Present]` lists |
| `scene_draw_wall_ns` | as `scene_draw_ns`, waits for locks and for a core included |
| `frame_cpu_ms` | the whole frame by the clock |
| `private_mb`, `working_mb` | the process's memory; on WARP this includes what would be video memory |
| `load_ms`, `reload_ms` | with `-Library` only: the present in which the scripts are loaded for the first time, and the one that loads them again after F10 |

All but the last four rows count the processor cycles of the recording thread, so other programs taking the core do not count. On a processor with two kinds of cores the bench keeps to the fast ones. Compare only runs from the same call.

The `pictures` line has a hash of the characters' target after the last frame. Two builds that draw the same have the same hash, if the frame counts are the same.

`-Library <folder>` loads the scripts in that folder as well and has them loaded again twice. The engine's `qaqr/bench/gen.exe` writes a library of any size in the shape of the public templates; its `Mods` folder is what this takes. The memory is that after three loads then.

`-Sample <prefix>` writes a sampling profile per kind of work instead, by function of the add-on: alone, with what it called, and which function of the add-on a system call, a lock or an allocation came from. It reads the `.map` beside the add-on. With `-BenchArgs --sample-loads` only the presents are sampled, from the first frame on, which shows a load.

`-Memory <prefix>` writes what the process holds at the end instead: the blocks of the heap by who asked for them, the resources and heaps of Direct3D 12 by type and by who made them, and the private memory by the size of its regions. Counting costs memory itself, so compare these files with each other and not with `private_mb` of a plain run. `none` is the process without the add-on. `-BenchArgs` passes options on, see the `Options` struct in `frame_bench.cpp`.

## Not covered

Shape keys through the game's two compute shaders, RabbitFX and ShaderRegex: they start from shaders of the game, known by their hash. Times on a graphics card: WARP runs on the processor.
