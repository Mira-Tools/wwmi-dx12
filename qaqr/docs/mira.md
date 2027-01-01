# Modules shared with the Direct3D 11 runtime

The engine's folder `DirectX11/Mira` (in `third_party/3Dmigoto`) holds features that know no graphics API: the control channel, script animation, `mira-options.ini` and `mira-binds.ini`, the match counts, the free camera, sounds and videos. How they are used is described in that repository under `qaqr/docs` and is the same here; the settings files lie in the WWMI folder beside `d3dx.ini`. This page is about what Direct3D 12 adds.

## Where the files are

| Path | What |
| --- | --- |
| `third_party/3Dmigoto/DirectX11/Mira` | The modules. `migoto_engine.vcxproj` copies the folder with its subfolders to `build_addon/3dm_src/Mira` and compiles every `.cpp` in it, so a new file needs no entry anywhere. Subfolders are libraries of their own and are compiled as plain C++, without the settings of the engine. What hooks Direct3D 11 stays out by `WwmiMiraSkip`: files named `…11.*`, `StageHost.cpp`, `MediaDevice.cpp`, and the picture options of that runtime (`Display` and what it switches), of which the add-on has its own. |
| `reshade_addon/mira/engine` | Compiled into the engine library, next to the engine's own types: the host (`host.cpp`), the frame (`engine_frame.cpp`), the matches (`match_port.cpp`), sounds and videos (`media_port.cpp`). Any `.cpp` put there is built. |
| `reshade_addon/mira` | Compiled into the add-on, next to the game's command lists and resources. `mira.h` is the only header the rest of the add-on includes. Any `.cpp` put there is built. |

A further module gets a file in `reshade_addon/mira`, its calls in `mira.h` and, if it does something once a frame, a line in `MiraDx12::Step`.

## The frame

`PortApi::PresentPre` calls `FrameBegin` before the `[Present]` list and `FrameInput` after the keys were dispatched, `PortApi::PresentPost` calls `FrameEnd` after the last list, where sounds and videos move on, all under the engine lock. `MiraDx12::Step` follows `PresentPre` on the same thread without the lock. With frame generation all of it happens once per frame of the game; the lists that are replayed for a generated frame do not touch the modules, and the `sound_` commands in them do nothing then.

While the add-on is switched off (F6) it does not step, the control channel does not answer either, and sounds go on unheard (`MiraDx12::Pause`).

## Control channel

`status` has the feature `dx12`. The command `dx12` returns what only this add-on has:

| Field | Meaning |
| --- | --- |
| `build` | its version and source commit |
| `frameGeneration` | the frames are presented by another thread than the game's |
| `rayTracing` | the add-on has switched itself off because the game ray traces |
| `meshMods`, `components` | Mods with a mesh, and the parts of all of them |

`version` in `status` is that of WWMI-DX12, not of the engine. `camera` and `matches` are as on Direct3D 11. `motion` answers `not_ready` and is missing among the features, see [Stage](#stage).

## Hiding the Mods

`mods hide`, `mods_key` and holding `show_original` leave the add-on running, unlike F6: uploads are still recognised, and what the game binds is still written down. In the engine no section runs for a draw, a dispatch or a texture while `G->fix_enabled` is false. The draw and dispatch hooks return early, which stops mesh replacement, skeletons, shape keys, RabbitFX and the textures of a part. Mod textures are taken out of the game's descriptor heaps, as the C1 switch does, and every slot is written down; so is every texture of the game that arrives meanwhile. When the Mods are shown again, all of these slots are looked at once.

What the add-on's own settings do (outlines, UID, decensor) stays. A Mod that hides the UID shows it while it is hidden.

Log: `HIDE: the Mods are hidden -- …` and `HIDE: the Mods are shown again -- …`.

## Matches and new hashes

Most sections on Direct3D 12 do not run through the engine's `checktextureoverride`: the add-on finds out which mesh a draw is and runs the section itself. So matches are counted in three places: where the engine checks a resource, where the add-on runs the sections of a hash or a component's section by name (`port_dispatch.cpp`), and where a texture of the game that a section names is put into a descriptor heap.

The rules that decide when a mesh goes by a new hash are the engine's (`MatchRules.*`, `qaqr/docs/match.md` there). `match_draws.cpp` feeds them the game's draws instead of the engine's checks, whose stand-in buffers have made-up hashes:

* The hash is the one Direct3D 11 would give, over all vertices of the mesh. Draws go by an address in a pool, so the number of vertices comes from the shape key stream bound along, or from every index the mesh's draws use, if that many vertices fill the room up to the next stream. A mesh for which neither works is left alone.
* Index and blend streams are copied in the add-on's own list at present and read once the card is done with it (`mesh_reader.cpp`). Nobody waits, one copy is under way at a time, and its memory is given back afterwards.
* The constants of the shape key loader are read where the dispatch is recorded: the game has written them to an upload heap by then.

A mesh that goes by a new hash has the scripts' hash for the whole add-on: `MiraDx12::IniHash` stands where hashes are computed (`draw_claim.cpp`), so the component table, the registry of Mods, the sets of meshes to skip and the look-alike tables need no change. Scripts under the same hash are judged one by one; the sections of those that do not fit do not run for the mesh.

The bones of up to eight meshes that the scripts still match are counted as well, to see whether the numbers in scripts hold for this game (`bones` in `matches`).

The add-on also claims a mesh when all index ranges of a Mod turn up in one frame, without looking at its hash. That is older than this and unchanged: such a Mod may already work after an update, and is counted as matched.

`mira-remap.txt` is the same file, with the same hashes, that the Direct3D 11 runtime writes.

## Camera

Direct3D 12 games write constants straight into upload heaps, so there is no call to take them from. `camera_cbs.cpp` changes them where a draw or a dispatch is about to be recorded with them, which is after the game filled them and before any list that reads them is executed.

Only what the bound shaders declare is looked at, by the size their DXIL states, and every address once a frame:

* buffers of 1 KiB and more, but for skeletons, until the View is known; then those as large as the View, and four others a frame;
* while another camera is shown, and once the View of this frame was written, also buffers of 64 bytes to 4 KiB that pixel and compute shaders read. A shader in whose buffers twelve looks found nothing of the camera is not looked at again, one in which something was found always is.

Constant buffers that are bound through descriptor tables are not seen; this game binds root addresses.

What compute shaders declare is read when their pipelines are made, and only if `mira-camera.ini` or `mira-stage.ini` exists at the start. When the file is made later and read with F10, View constants that only compute shaders use keep the game's camera until the next start.

Log, every 600 frames with another camera and when it ends: `CAMERA: 600 frame(s): a frame has 2.0 View(s) and 1.0 other constants written, 3.0 buffers read, 16.4 KB in all, in 40 us`. On Direct3D 12 the lines of the camera itself are in `d3d11_log.txt`, if `d3dx.ini` asks for one.

## Sounds and videos

The syntax and `mira-media.ini` are those of the engine's `qaqr/docs/media.md`. Sounds have nothing to do with the graphics API.

On Direct3D 11 the draw that first binds a video in a frame puts the picture into its texture. Here draws are recorded on several threads, and a texture that replaces one of the game's (`this = ResourceScreen`) lies in the game's descriptor heaps, where nothing asks for it again. So whoever binds a video only leaves word, and `MediaFrame` gives each video that was looked at the picture of that moment, in the add-on's own list at present. The next frame draws with it: one frame later than on Direct3D 11.

* A video counts as looked at when a list binds it, or when the game copies or draws a descriptor that holds its texture, which the texture store writes down for the memory budget anyway. 250 ms without either, and its clock stands still.
* After three seconds the decoder, the file and the memory for pictures go. The texture itself goes too if lists bind it. One in the game's descriptor heaps stays until the next reload, 8 MB for 1080p, since only its use tells that the video is wanted again. It shows the last picture until the decoder is back.
* The card decodes on a Direct3D 11 device of its own. Direct3D 12 opens the two textures that device shares and copies the picture that is due. Without that, or with `hardware = 0`, pictures come from the processor through three upload buffers of the picture's size.
* `mips = 0` works the smaller levels out in a compute shader (`VideoMips.hlsl`), through a buffer a third larger than the picture.

Sections with `this =` run where the add-on places a texture, not in every draw, so `sound_` commands belong into `[Present]`, a key, or the section of a mesh.

## Stage

Characters that dance to motions (`Mira/Stage.h`, the engine's `qaqr/docs/motion.md`) are not there yet. `reshade_addon/mira/stage.cpp` says so to who asks and has everything the add-on calls for it:

| Call | When, and on which thread |
| --- | --- |
| `MiraDx12::StageStep` | Once a frame of the game, in `Step`: on the thread that steps, without the engine lock, after `[Present]` and the keys. Returns `kWatchStage` while the calls below are wanted. |
| `MiraDx12::StageDraw` | Before anything else of the add-on looks at an indexed draw, on whichever thread records it. The constants the draw has bound were written by then, as the game fills upload heaps before it records. |
| `MiraDx12::StageShapeKeys` | Before the Mods' work for a dispatch of the game's shape key loader, its output resolved (`SkU0Ident`). |
| `MiraDx12::StageShapeKeysEnd` | After it. ReShade calls before a dispatch is recorded, not after, so what has to follow it at once needs the dispatch recorded here: return true then. What was bound may as well stay until the next call finds it still bound. |
| `Mira::StageReload` | In `ReloadConfig`, under the engine lock, on the thread that steps. |
| `Mira::StageCommand` | With the other commands of the control channel, before `[Present]`, under the engine lock, on the thread that steps. |
| `MiraDx12::StageShutdown` | Before the code is unloaded. |

`BindRootCbv` puts a table in the place of the game's: on the list, and in what the add-on wrote down about the list (`g_command_lists`), which is where merged skeletons, the copies of a character and scripts take `vs-cb3` and `vs-cb4` from. `g_layouts.BoneRoots` tells their root parameters. When the game binds its next one, the record says so; until then the game believes that its own is still bound.

Whoever adds the stage replaces `stage.cpp` and deletes `engine/commands_port.cpp` together with its exclusion in `migoto_engine.vcxproj`.

## Tests

`qaqr/tests/mira.ps1`, after the Release build: the add-on's objects on the software adapter with a made-up game. `control` has a client on the pipe and hides and shows Mods, `match` moves a skinned mesh to another hash, `camera` reads the changed constants back from the card, `stage` draws with a table bound in place of the game's, `media` puts a video into a slot of the game's and binds another, and plays silence. `-Hardware` runs `camera` and `media` on the graphics card, with its upload heaps and its video engine. With `MIRA_DEBUG_LAYER=1` in the environment, what the debug layer of Direct3D complains about fails the test; Windows has it as the optional feature Graphics Tools.
