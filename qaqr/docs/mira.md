# Modules shared with the Direct3D 11 runtime

The engine's folder `DirectX11/Mira` (in `third_party/3Dmigoto`) holds features that know no graphics API: the control channel, script animation, `mira-options.ini` and `mira-binds.ini`, the match counts. How they are used is described in that repository under `qaqr/docs` and is the same here; the settings files lie in the WWMI folder beside `d3dx.ini`. This page is about what Direct3D 12 adds.

## Where the files are

| Path | What |
| --- | --- |
| `third_party/3Dmigoto/DirectX11/Mira` | The modules. `migoto_engine.vcxproj` copies the folder with its subfolders to `build_addon/3dm_src/Mira` and compiles every `.cpp` in it, so a new file needs no entry anywhere. Subfolders are libraries of their own and are compiled as plain C++, without the settings of the engine. Files named `…11.*` (`Camera11`, `HostD3D11`) hook Direct3D 11 and stay out. |
| `reshade_addon/mira/engine` | Compiled into the engine library, next to the engine's own types: the host (`host.cpp`), the frame (`engine_frame.cpp`), the matches (`match_port.cpp`). Any `.cpp` put there is built. |
| `reshade_addon/mira` | Compiled into the add-on, next to the game's command lists and resources. `mira.h` is the only header the rest of the add-on includes. Any `.cpp` put there is built. |

A further module gets a file in `reshade_addon/mira`, its calls in `mira.h` and, if it does something once a frame, a line in `MiraDx12::Step`.

## The frame

`PortApi::PresentPre` calls `FrameBegin` before the `[Present]` list and `FrameInput` after the keys were dispatched, `PortApi::PresentPost` calls `FrameEnd` after the last list, all under the engine lock. `MiraDx12::Step` follows `PresentPre` on the same thread without the lock. With frame generation all of it happens once per frame of the game; the lists that are replayed for a generated frame do not touch the modules.

While the add-on is switched off (F6) it does not step, and the control channel does not answer either.

## Control channel

`status` has the feature `dx12`. The command `dx12` returns what only this add-on has:

| Field | Meaning |
| --- | --- |
| `build` | its version and source commit |
| `frameGeneration` | the frames are presented by another thread than the game's |
| `rayTracing` | the add-on has switched itself off because the game ray traces |
| `meshMods`, `components` | Mods with a mesh, and the parts of all of them |

`version` in `status` is that of WWMI-DX12, not of the engine.

## Hiding the Mods

`mods hide` and `mods_key` leave the add-on running, unlike F6: uploads are still recognised, and what the game binds is still written down. In the engine no section runs for a draw, a dispatch or a texture while `G->fix_enabled` is false. The draw and dispatch hooks return early, which stops mesh replacement, skeletons, shape keys, RabbitFX and the textures of a part. Mod textures are taken out of the game's descriptor heaps, as the C1 switch does, and every slot is written down; so is every texture of the game that arrives meanwhile. When the Mods are shown again, all of these slots are looked at once.

What the add-on's own settings do (outlines, UID, decensor) stays. A Mod that hides the UID shows it while it is hidden.

Log: `HIDE: the Mods are hidden -- …` and `HIDE: the Mods are shown again -- …`.

## Matches and new hashes

Most sections on Direct3D 12 do not run through the engine's `checktextureoverride`: the add-on finds out which mesh a draw is and runs the section itself. So matches are counted in three places: where the engine checks a resource, where the add-on runs the sections of a hash or a component's section by name (`port_dispatch.cpp`), and where a texture of the game that a section names is put into a descriptor heap.

The rules that decide when a mesh goes by a new hash are the engine's (`MatchRules.*`, `qaqr/docs/match.md` there). `match_draws.cpp` feeds them the game's draws instead of the engine's checks, whose stand-in buffers have made-up hashes:

* The hash is the one Direct3D 11 would give, over all vertices of the mesh. Draws go by an address in a pool, so the number of vertices comes from the shape key stream bound along, or from every index the mesh's draws use, if that many vertices fill the room up to the next stream. A mesh for which neither works is left alone.
* Index and blend streams are copied in the add-on's own list at present and read once the card is done with it (`mesh_reader.cpp`). Nobody waits, one copy is under way at a time, and its memory is given back afterwards.
* The constants of the shape key loader are read where the dispatch is recorded: the game has written them to an upload heap by then.

A mesh that goes by a new hash has the scripts' hash for the whole add-on: `MiraDx12::IniHash` stands where hashes are computed (`draw_claim.cpp`), so the component table, the registry of Mods, the sets of meshes to skip and the look-alike tables need no change. Scripts under the same hash are judged one by one; the sections of those that do not fit do not run for the mesh.

The add-on also claims a mesh when all index ranges of a Mod turn up in one frame, without looking at its hash. That is older than this and unchanged: such a Mod may already work after an update, and is counted as matched.

`mira-remap.txt` is the same file, with the same hashes, that the Direct3D 11 runtime writes.

## Tests

`qaqr/tests/mira.ps1`, after the Release build: the add-on's objects on the software adapter with a made-up game. `control` has a client on the pipe and hides and shows Mods, `match` moves a skinned mesh to another hash.
