# Modules shared with the Direct3D 11 runtime

The engine's folder `DirectX11/Mira` (in `third_party/3Dmigoto`) holds features that know no graphics API: the control channel, script animation, `mira-options.ini` and `mira-binds.ini`, single Mods switched off and on, the match counts, the free camera, sounds and videos, dances, the costs of Mods, and what changes the game's own objects. How they are used is described in that repository under `qaqr/docs` and is the same here; the settings files lie in the WWMI folder beside `d3dx.ini`. This page is about what Direct3D 12 adds.

## Where the files are

| Path | What |
| --- | --- |
| `third_party/3Dmigoto/DirectX11/Mira` | The modules. `migoto_engine.vcxproj` copies the folder with its subfolders to `build_addon/3dm_src/Mira` and compiles every `.cpp` in it, so a new file needs no entry anywhere. Subfolders are libraries of their own and are compiled as plain C++, without the settings of the engine. What hooks Direct3D 11 stays out by `WwmiMiraSkip`: files named `…11.*`, `StageHost.cpp`, `MediaDevice.cpp`, and the picture options of that runtime (`Display` and what it switches), of which the add-on has its own. |
| `reshade_addon/mira/engine` | Compiled into the engine library, next to the engine's own types: the host (`host.cpp`), the frame (`engine_frame.cpp`), the matches (`match_port.cpp`), sounds and videos (`media_port.cpp`), Mods that are switched (`pack_port.cpp`). Any `.cpp` put there is built. |
| `reshade_addon/mira` | Compiled into the add-on, next to the game's command lists and resources. `mira.h` is the only header the rest of the add-on includes. Any `.cpp` put there is built. |

A further module gets a file in `reshade_addon/mira`, its calls in `mira.h` and, if it does something once a frame, a line in `MiraDx12::Step`.

The engine is a library here, of which the linker takes what somebody asks for. A file that only adds itself to a list when the program starts is left out without a word. `mira.cpp` names `Mira::Game::added` for the features of the game layer; another file like that needs the same.

## The frame

`MiraDx12::StepStage` comes first, without the engine lock: the dancers get the pose of the next picture, so what `[NativeMotionClock…]` sections and the camera read of a performance in the same frame is of that one. `PortApi::PresentPre` calls `FrameBegin` before the `[Present]` list and `FrameInput` after the keys were dispatched, `PortApi::PresentPost` calls `FrameEnd` after the last list, where sounds and videos move on, all under the engine lock. `MiraDx12::Step` follows `PresentPre` on the same thread without the lock. With frame generation all of it happens once per frame of the game; the lists that are replayed for a generated frame do not touch the modules, and the `sound_` commands, `sound.play` and `sound.stop` in them do nothing then.

While the add-on is switched off (F6) it does not step, the control channel does not answer either, and sounds go on unheard (`MiraDx12::Pause`).

## Control channel

`status` has the feature `dx12`. The command `dx12` returns what only this add-on has:

| Field | Meaning |
| --- | --- |
| `build` | its version and source commit |
| `frameGeneration` | the frames are presented by another thread than the game's |
| `rayTracing` | the add-on has switched itself off because the game ray traces |
| `meshMods`, `components` | Mods with a mesh, and the parts of all of them |

`version` in `status` is that of WWMI-DX12, not of the engine. `camera` and `matches` are as on Direct3D 11. `motion` is there as well, see [Stage](#stage).

`settings` knows `camera`, `match`, `media`, `packs` and `stage`, and in the game itself `game`. `display` and `video` are settings of the Direct3D 11 runtime and give `not_found`; the add-on's own are in `wwmi_dx12.ini`.

## Hiding the Mods

`mods hide`, `mods_key` and holding `show_original` leave the add-on running, unlike F6: uploads are still recognised, and what the game binds is still written down. In the engine no section runs for a draw, a dispatch or a texture while `G->fix_enabled` is false. The draw and dispatch hooks return early, which stops mesh replacement, skeletons, shape keys, RabbitFX and the textures of a part. Mod textures are taken out of the game's descriptor heaps, as the C1 switch does, and every slot is written down; so is every texture of the game that arrives meanwhile. When the Mods are shown again, all of these slots are looked at once.

What the add-on's own settings do (outlines, UID, decensor) stays. A Mod that hides the UID shows it while it is hidden.

Log: `HIDE: the Mods are hidden -- …` and `HIDE: the Mods are shown again -- …`.

## Switching single Mods

`pack` and `mira-packs.ini` are those of the engine's `qaqr/docs/control.md` and `options.md`. What the engine does for its lists is the same. The sections of meshes and textures are run by the add-on, which also holds a good deal of what a Mod is made of, so it asks for the part of a folder (`MiraPort::PartOf`) in these places:

| | Off | While it rehearses |
| --- | --- | --- |
| A section run by the add-on (`RunSection` in `port_dispatch.cpp`) | does not run | runs |
| A draw of a mesh several Mods are for (`PickSharedRangeSlot`) | another one's, or the game's own | the one's that is still there |
| A draw of a mesh only it is for | the game's | its section runs for what it computes, the game's mesh is drawn |
| The skeletons and shape keys the add-on replays | not worked out | worked out |
| Textures in place of the game's | its own are taken out of the descriptor heaps, and the sections of the others are asked again | its sections are run for the textures on the screen, which has them loaded |
| Shader changes of `[ShaderRegex]` | the patches for shaders it has a part in are put aside (`RegexPatchStore::Switched`), and planned again without it | as off |
| Mesh buffers | let go of after ten seconds | loaded |
| Textures in memory | let go of after ten seconds, as those without room are | loaded |

* A rehearsal ends when the meshes of the Mods in question that are on the screen and the textures they asked for are in memory, after three frames at the least and five seconds at the most (`PacksReady`). So the first use of a Mod takes longer to answer than the next one, and the picture stays as it was until then.
* What a list binds, draws or hands to RabbitFX while it rehearses goes nowhere: `MiraPort` puts the engine's bindings back, and the add-on's context writes nothing to the game's command list.
* Commands collect what they bind and write it when something needs it. So the slots are settled before a rehearsal ends, or what is left of it would reach the game's draw that follows.
* Each section is given what the game has bound, whoever ran before it. So a rehearsing section does not see the bindings of the one that leaves, which Direct3D 11 takes care of with a witness.
* What shaders read is left alone until the card is done with the pictures that were drawn before the switch. Only the slots that the game copies its descriptors from change at once. Otherwise the last picture would be half of the one Mod and half of the other.
* A patch for a shader that two Mods have changed together and only one will change now is built in the background, as at the start. Until it is ready the shader is the game's.
* A namespace whose scripts lie in several folders goes by the folder of its first section.

Log: `PACKS: 2 Mod folder(s) switched off or on, with 24 texture rule(s) -- …`, `PACKS: 120 slot(s) that shaders read were given the game's texture back …` a few frames later, and `PACKS: 24 texture(s) of switched off Mods let go of`.

## Costs

`perf` replies as on Direct3D 11 (the engine's `qaqr/docs/control.md`). What is measured is what the add-on takes of the processor inside the calls of the game:

| Stage | |
| --- | --- |
| `draws`, `dispatches` | the hooks of these, with everything a Mod does for them |
| `uploads` | recognising textures, copies of buffers, and the shadow of the descriptor heaps |
| `resources` | resources, views and pipelines that are made or freed |
| `shaders` | of that, pipelines: reading their shaders, and the variants made of them on the same thread |
| `present` | everything once a frame, at the frame's end and at the present |

Work on threads of the add-on's own (loading, translating shaders) is in none of them, and neither is what ReShade takes. The times of threads that record at the same time add up. `usage` and `budget` are what Windows accounts to the game, and `mods` is what textures and mesh buffers of Mods take.

While nobody asks, a hook costs one more test (`Mira::Perf::Sampling`). The card's times are in the add-on's own panel, as before.

## The game's objects

`mira-game.ini` and the command `game`: weather, picture, effects, interface, voices, close-ups and guests, as in the engine's `qaqr/docs/game.md` and `objects.md`. They know no graphics API and are the same files here. `mira-game.ini`, `mira-game-report.txt`, `mira-game-cache.txt` and `mira-game.mark` lie in the WWMI folder, as the engine takes the folder from `GetModuleFileName(migoto_handle)`, which is redirected (`Runtime.cpp` is therefore compiled like the files of the engine and not like those of a library). Nothing is written beside the game.

The mark tells the next start that the last one ended in a crash. It goes when the layer is switched off, when the add-on is taken out, and when the process ends as it should: `DllMain` calls `MiraDx12::ProcessExit` for that, as ReShade may not get to the add-on's own end.

Without `mira-game.ini` a frame costs one test.

## Matches and new hashes

Most sections on Direct3D 12 do not run through the engine's `checktextureoverride`: the add-on finds out which mesh a draw is and runs the section itself. So matches are counted in three places: where the engine checks a resource, where the add-on runs the sections of a hash or a component's section by name (`port_dispatch.cpp`), and where a texture of the game that a section names is put into a descriptor heap.

The rules that decide when a mesh goes by a new hash are the engine's (`MatchRules.*`, `qaqr/docs/match.md` there). `match_draws.cpp` feeds them the game's draws instead of the engine's checks, whose stand-in buffers have made-up hashes:

* Only draws with a skinned pipeline are looked at, which the bind of the pipeline notes (`CmdState::skinned`). For the rest it is one test.
* The hash is the one Direct3D 11 would give, over all vertices of the mesh. Draws go by an address in a pool, so the number of vertices comes from the shape key stream bound along, or from every index the mesh's draws use, if that many vertices fill the room up to the next stream. A mesh for which neither works is left alone.
* Index and blend streams are copied in the add-on's own list at present and read once the card is done with it (`mesh_reader.cpp`). Nobody waits, one copy is under way at a time, and its memory is given back afterwards.
* The constants of the shape key loader are read where the dispatch is recorded: the game has written them to an upload heap by then.

A mesh that goes by a new hash has the scripts' hash for the whole add-on: `MiraDx12::IniHash` stands where hashes are computed (`draw_claim.cpp`), so the component table, the registry of Mods, the sets of meshes to skip and the look-alike tables need no change. Scripts under the same hash are judged one by one; the sections of those that do not fit do not run for the mesh.

`matches forget`, a reload, and `settings` with another `mira-match.ini` start the rules over. The present that answers the command then takes back every hash that stood in for another (`MatchFrame`) and drops the reads of bones that are under way (`MatchStep`). Draws are recorded meanwhile: whoever still looks at what was there before finds it unchanged, and an answer that was asked for before (`MatchStarts`) no longer counts.

The bones of up to eight meshes that the scripts still match are counted as well, to see whether the numbers in scripts hold for this game (`bones` in `matches`).

The add-on also claims a mesh when all index ranges of a Mod turn up in one frame, without looking at its hash. That is older than this and unchanged: such a Mod may already work after an update, and is counted as matched.

`mira-remap.txt` is the same file, with the same hashes, that the Direct3D 11 runtime writes.

## Camera

Direct3D 12 games write constants straight into upload heaps, so there is no call to take them from. `camera_cbs.cpp` changes them where a draw or a dispatch is about to be recorded with them, which is after the game filled them and before any list that reads them is executed.

Only what the bound shaders declare is looked at, by the size their DXIL states, and every address once a frame:

* buffers of 1 KiB and more, but for skeletons, until the View is known; then those as large as the View, and four others a frame;
* while another camera is shown, and once the View of this frame was written, also buffers of 64 bytes to 4 KiB that pixel and compute shaders read. A shader in whose buffers twelve looks found nothing of the camera is not looked at again, one in which something was found always is.

Constant buffers that are bound through descriptor tables are not seen; this game binds root addresses.

What compute shaders declare is read when their pipelines are made, and only if `mira-camera.ini` or `mira-stage.ini` exists at the start. When the file is made later and read with F10 or `settings`, View constants that only compute shaders use keep the game's camera until the next start.

Log, every 600 frames with another camera and when it ends: `CAMERA: 600 frame(s): a frame has 2.0 View(s) and 1.0 other constants written, 3.0 buffers read, 16.4 KB in all, in 40 us`. On Direct3D 12 the lines of the camera itself are in `d3d11_log.txt`, if `d3dx.ini` asks for one.

### The input

While the camera flies, the keys and the mouse are kept from the game, as the engine's `qaqr/docs/camera.md` describes under `take_input`. The add-on has no hook for it: it asks ReShade to do what it does for its own overlay (`effect_runtime::block_input_next_frame`), at every present, those of generated frames included (`camera_input.cpp`). What that covers, read from ReShade's source and, where a program can find out by itself, tried with ReShade 6.9.1:

| The game reads | |
| --- | --- |
| window messages: keys, characters, mouse buttons, wheel, movement | Kept from it. |
| raw input of the keyboard and the mouse, by `WM_INPUT` and by `GetRawInputBuffer` | Kept from it. Reports of other devices pass. |
| `GetAsyncKeyState`, `GetKeyState`, `GetKeyboardState` | No key is down, whoever asks. |
| XInput | **Not kept.** A gamepad plays the character and, with `pad=on`, flies the camera at the same time. |
| the libraries for PlayStation and Switch controllers | Not kept. |

* Everybody is told that no key is down, the add-on as well. So the engine and its modules ask through `Mira/Keys.h`, and get what ReShade knows from the messages. The camera's own keys, those of the Mods and the add-on's work as before. Left and right Shift, Ctrl and Alt are not told apart meanwhile.
* A key that the game saw go down is let go of for it before the input is kept, three presents later. ReShade would pass the real release of a key, but not of a mouse button.
* The mouse turns the view by the way of the cursor, which ReShade frees and does not let anybody put back. It starts in the middle if the game hides it. At the edge of the screen the view goes on turning until the mouse comes back. On a second screen a click leaves the game.
* `take_input=keys` is the same as `on`: ReShade keeps everything or nothing.
* ReShade's setting "Input processing" has to be "Block all input when overlay is visible", its default. With `RESHADE_DISABLE_INPUT_HOOK` in the environment nothing is kept.

Log: `CAMERAINPUT: ReShade keeps the keys and the mouse from the game`, `the game has the keys and the mouse again`, and once `ReShade lets the keys through to the game` if it finds that out.

### Characters near the camera

`no_fade` of `mira-camera.ini`. `fade_dxil.cpp` finds in DXIL what the engine's `FadeShader.cpp` finds in DXBC; what makes them certain enough is the same code (`Mira/NearFade.h`). It goes the way of the decensor: for each pipeline that draws a character, a variant with the changed pixel shader is made by the worker and bound instead, also where a Mod changes the shader (RabbitFX, `ShaderRegex`, blending, input layouts). The two are apart from each other: the decensor makes the fixed opacity harmless, this the one that knows the distance, and every combination is a variant of its own, kept in `wwmi_dx12/cache`.

A character is what the decensor takes for one: a mesh whose shader reads the stream of shape keys, or one that a Mod replaces. At least one Mod with a mesh has to be loaded for draws to be looked at.

With `no_fade=camera` the variants are made while the camera is still off, from the first time a character is drawn. Until one is ready its character dissolves.

Log: `NEARFADE: 14 pixel shader(s) of characters can be drawn without dissolving near the camera, 2 have it and are left as they are`, and for each shader `RFXDECENSOR ps=…: PATCHED …; near fade: %23 -> 1`. The reason a shader is left is in its `NOT patched` line, with the debug log on. `camera` on the control channel has the two numbers.

## Sounds and videos

The syntax and `mira-media.ini` are those of the engine's `qaqr/docs/media.md`. Sounds have nothing to do with the graphics API.

On Direct3D 11 the draw that first binds a video in a frame puts the picture into its texture. Here draws are recorded on several threads, and a texture that replaces one of the game's (`this = ResourceScreen`) lies in the game's descriptor heaps, where nothing asks for it again. So whoever binds a video only leaves word, and `MediaFrame` gives each video that was looked at the picture of that moment, in the add-on's own list at present. The next frame draws with it: one frame later than on Direct3D 11.

* A video counts as looked at when a list binds it, or when the game copies or draws a descriptor that holds its texture, which the texture store writes down for the memory budget anyway. 250 ms without either, and its clock stands still.
* After three seconds the decoder, the file and the memory for pictures go. The texture itself goes too if lists bind it. One in the game's descriptor heaps stays until the next reload, 8 MB for 1080p, since only its use tells that the video is wanted again. It shows the last picture until the decoder is back.
* The card decodes on a Direct3D 11 device of its own. Direct3D 12 opens the two textures that device shares and copies the picture that is due. Without that, or with `hardware = 0`, pictures come from the processor through three upload buffers of the picture's size.
* `mips = 0` works the smaller levels out in a compute shader (`VideoMips.hlsl`), through a buffer a third larger than the picture.

Sections with `this =` run where the add-on places a texture, not in every draw, so `sound_` commands belong into `[Present]`, a key, or the section of a mesh.

## Stage

Characters dance to MikuMikuDance motions, as on Direct3D 11: what it does and how it is used is in the engine's `qaqr/docs/motion.md`. `mira-stage.ini` and `MMD` lie beside `d3dx.ini`. This is the part that knows Direct3D 12 (`stage.cpp`, `stage_tables.h`, `stage_mesh.cpp`).

The game fills its bone tables in upload heaps, where nobody is told of it, and records on several threads. So a table is known by its address and looked at where a draw is about to be recorded with it:

* A draw whose shader does not skin, or has no buffer of 12288 bytes in `vs-cb3` or `vs-cb4`, costs a look at what its pipeline declares, once learnt.
* The first draw that shows a table in a frame is decided under one lock. The placement in `vs-cb2` tells whose it is: the sections of one character have the same one, and it stands near where it stood. Two in one place, a character and the image it leaves behind, are told apart by the bones their sections share and by the table of the last frame in `vs-cb3`.
* Every other draw with these tables, from whichever pass and thread, finds what was decided without a lock.
* Only the tables of those who dance are read, as many bones as their sections use, once a frame, and before the lock is taken. The tables of a mesh whose skeleton is being worked out are read whole, in every sixth frame, and those of copies in one place always.
* While nobody dances and no skeleton is being worked out, only every fourth frame is looked at, to know who is there.

What stands in for a table lies in an upload heap of the add-on, one place for each table, whatever number of passes reads it. A place is used again after eight frames and when the card is done with it. 64 tables are a megabyte, more are made between two frames, and all of it is given back ten seconds after the last dance. The table of the last frame is the one that was shown in the last frame, so motion vectors, and with them frame generation, follow the dance.

`BindRootCbv` binds it as if the game had: on the list, and in what the add-on wrote down about the list (`g_command_lists`), which is where merged skeletons and scripts take `vs-cb3` and `vs-cb4` from. So a Mod's body dances like the game's. The game does not bind again what it believes to be bound; `CmdBlock::stage` remembers its own table for the draws that want it back. The copies of a character are still told apart by that one (`StageBehind`), because two who dance the same look the same.

| Call | When, and on which thread |
| --- | --- |
| `MiraDx12::StageStep` | Once a frame of the game, in `StepStage`: on the thread that steps, without the engine lock, before `[Present]` and the keys. Returns `kWatchStage` while the calls below are wanted. |
| `MiraDx12::StageDraw` | Before anything else of the add-on looks at an indexed draw, on whichever thread records it. |
| `MiraDx12::StageShapeKeys` | Before the Mods' work for a dispatch of the game's shape key loader, its output resolved (`SkU0Ident`): expressions go into its weights. They stay bound, and the next call knows them. |
| `MiraDx12::StageRecordReads` | With the other copies in the present pass's list: the vertices of a mesh, once. |
| `MiraDx12::StageForget` | A pipeline is gone. |
| `Director::hold` | In `StageStep`, when `freeze_pose` of the free camera changes. The stage is on from then until everybody goes on, also without `mira-stage.ini`. Each table is read whole in the one frame that is kept, and none after it. |
| `Mira::StageReload`, `Mira::StageCommand` | In `ReloadConfig` and with the other commands of the control channel, under the engine lock, on the thread that steps. |
| `MiraDx12::StageShutdown` | Before the code is unloaded. |

Faces that no `faces.ini` describes are looked at once a dancer has one (`stage_face.cpp`): the two buffers that the shape key shader reads, which say what vertices a key moves and how far, and, from the next draw of the character that shows the result, where these vertices are at rest. Both are copied in the present pass's list and read when the card is done with them, so nobody waits for it. Which key means what is found out on a thread of the stage's. What a tool confirms or rejects is kept in `mira-faces.ini` beside `d3dx.ini`, which is read again like the others.

Without `mira-stage.ini` `kWatchStage` is never set, and a draw costs the one test of `g_watch` that it did before.

Limits:

* Frames are counted from step to step. A draw of the next frame that is recorded before this frame's present would show the game's pose in that pass. The rest of the add-on relies on the same order.
* With frame generation the stage steps once per frame of the game. The frames in between are made from pictures; no list is recorded for them.
* Ray tracing skins characters into its own geometry by a compute shader that reads other tables. That geometry, and with it reflections and shadows that are traced, keeps the game's pose. A build without the ray tracing module switches itself off while the game ray traces, and the stage with it; with the option that keeps Mods without a mesh going, characters dance in what is rasterised with their bones in `vs-cb4` and nowhere else.
* While the add-on is off (F6) the game's pose shows and the music goes on.

Log, every 600 frames with a dancer: `STAGE: 600 frames: 53.0 draws looked at and 22.0 tables read (24.9 KB) a frame, 22.0 bound in place of the game's, in 216 us on all threads that record, 45.0 us of them waiting; the longest draw took 44 us`. The lines of the stage itself begin with `Stage:`.

## Tests

`qaqr/tests/mira.ps1`, after the Release build: the add-on's objects on the software adapter with a made-up game. `control` has a client on the pipe, hides and shows Mods and has settings read again, `scripts` reads every line of several loads of changing length while the text is there and asks for it again when it is gone, and has a buffer evicted that a command had bound, `textures` has textures with the same file loaded, made smaller, let go of and brought back with one of them on the screen, `match` moves a skinned mesh to another hash and has that forgotten while three threads draw it, `camera` reads the changed constants back from the card, `stage` draws with a table bound in place of the game's, `dance` has four threads record five passes of four characters, lets them dance and stand still, and reads back where the card put their vertices, `media` puts a video into a slot of the game's and binds another, and plays silence, `packs` puts one Mod in the place of another and looks at what is drawn and bound in every frame between, and `objects` runs itself as a program with the game's name, the engine's made-up Unreal and a window on a desktop of its own. `-Hardware` runs `camera`, `dance` and `media` on the graphics card, with its upload heaps and its video engine. With `MIRA_DEBUG_LAYER=1` in the environment, what the debug layer of Direct3D complains about fails the test; Windows has it as the optional feature Graphics Tools. `MIRA_LOG=<file>` has the add-on's log written there.

`features.ps1 -Only packs` switches the outfits of three moving characters through a real ReShade, there and back, and compares every picture with that of a run with only the one or the other; then the same with one outfit and the game's own characters. `-Only perf` has the costs of the bench's frame told.

No test is heard: `silent.h` takes the warning tones of the engine out of the program, and the scripts are written with `show_warnings = 0`.

`qaqr/tests/input.ps1` is a program beside a real ReShade that flies the camera by window messages alone and looks at which of them reach its window. `compat.ps1` also draws made-up shaders with a near fade, before and after the change.
