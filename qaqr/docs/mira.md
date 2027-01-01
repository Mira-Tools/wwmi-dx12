# Modules shared with the Direct3D 11 runtime

The engine's folder `DirectX11/Mira` (in `third_party/3Dmigoto`) holds features that know no graphics API: the control channel, script animation, `mira-options.ini` and `mira-binds.ini`. How they are used is described in that repository under `qaqr/docs` and is the same here; the settings files lie in the WWMI folder beside `d3dx.ini`. This page is about what Direct3D 12 adds.

## Where the files are

| Path | What |
| --- | --- |
| `third_party/3Dmigoto/DirectX11/Mira` | The modules. `migoto_engine.vcxproj` copies the folder with its subfolders to `build_addon/3dm_src/Mira` and compiles every `.cpp` in it, so a new file needs no entry anywhere. Subfolders are libraries of their own and are compiled as plain C++, without the settings of the engine. Files named `…11.*` (`Camera11`, `HostD3D11`) hook Direct3D 11 and stay out. |
| `reshade_addon/mira/engine` | Compiled into the engine library, next to the engine's own types: the host (`host.cpp`), the frame (`engine_frame.cpp`). Any `.cpp` put there is built. |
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

## Tests

`qaqr/tests/mira.ps1`, after the Release build: the add-on's objects on the software adapter with a made-up game. `control` has a client on the pipe and hides and shows Mods.
