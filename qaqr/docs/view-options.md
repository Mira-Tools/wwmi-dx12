# What the picture shows: interface, outlines, texture size, ray tracing

Every setting is in the `wwmi-dx12` window of ReShade (`[Home]`) and in `wwmi_dx12.ini`, section `[wwmi-dx12]`. All are off, or the game's own, by default, and cost nothing then.

| Setting | `wwmi_dx12.ini` | |
|---|---|---|
| Hide the game's interface | `hud_key=F8` (a letter, a digit, `F1` to `F24`, a `VK_` name) | The box in the window and the key do the same. The state is not saved. |
| Character outline width | `outline_width=100` (25 to 300, in steps of 25) | Percent of the game's own width. |
| Largest side of a mod texture | `tex_max_size=0` (`4096`, `2048`, `1024`, `512`) | Takes effect after F10. |
| Mod textures with ray tracing on | `rt_textures=0` | Read when the game first ray traces. |

## Hiding the interface

A pipeline counts as interface when its vertices are the engine's own interface vertices (Slate: four texture coordinates, two for the material, a 2D position, a colour) or its pixel shader takes the inputs the game's interface materials share. Its draws are left out while they go to a colour target of the back buffer's size with no depth buffer. What the game draws into smaller targets (a minimap, a 3D portrait) still runs, its result is just not put on the screen.

Input does not change: a menu opened meanwhile is there, but not visible. Escape therefore brings everything back. WWMI's own messages and ReShade's window stay.

An interface drawn into a target of another size (a render scale that the interface follows) is not recognised and stays.

## Outline width

The game draws a character's outline as a second, slightly larger copy of its mesh. The add-on replaces that pass's pipeline by a copy whose vertex shader multiplies the outward push, in the position and in the motion it writes. Mods are drawn with the same pipeline, so their outlines follow.

Each width prepares its shaders once, in the background, the first time it is used; until then the game's width shows. The colour of the line comes from the material's textures and cannot be set here. A shader whose push is not found keeps its width. The log (Debug log on) says `OUTLINE vs=<hash> at <width>%: patched` or why not.

`Hide character outlines` wins over the width.

## Largest side of a mod texture

A larger DDS file starts at its first stored mip level that fits. Nothing is decoded or resampled. A file without smaller levels loads whole. Only textures that replace a game texture and load in the background are limited (`tex_background=1`, the default); what a mod's own shaders read is always full size. The texture budget still works on top, from the limited size down. The log's `TEXDEFER` lines count the textures asked for below their stored size.

## Ray tracing

By default the add-on stops when the game builds its first ray-tracing structure, until the game restarts.

With `rt_textures=1` it stops only what belongs to mods that bring a mesh: their components, their shape keys and their textures, which are made for that mesh. Mods of textures alone, interface mods and the add-on's own options go on. The log says `RT TEXTURES` once. Reflections and other ray-traced light read the game's data and may show its own textures.

Why meshes cannot go on with ray tracing:

* With ray tracing the game skins a character once, in a compute pass, and both the ray-tracing structures and the character's draws read its result. The draws use a vertex shader without bones, and no bone buffer is bound to them.
* A mod's mesh has other vertices. It needs the bones, so they would have to be taken from the compute pass: which of its dispatches belongs to which part of which character, its bone ranges, its first vertex and its shape keys.
* The mod's mesh would then be skinned by a compute pass of our own, this frame's and the last one's, and put in place of everything the vertex shader fetches (position, last position, tangents, texture coordinates).

The structures could stay the game's, so reflections and ray-traced shadows would show the original body. The layout of that compute pass and of the vertex shader can only be read from the running game with ray tracing on, and a mistake puts exploded meshes on the screen or hangs the card, so nothing of this is attempted here.

## WWMI's keys and messages

* `F12` shows WWMI's user guide, `Ctrl+F12` the one for mod developers, `Alt+F12` switches the 0.6.X Compatibility Mode, `X` hides its messages. The guides' text is replaced by what applies on DirectX 12.
* The startup line names both versions.
* `F6` is the add-on's: it stops all mod work, where WWMI's own only tells the mods. Switching back on shows WWMI's note.
* `show_original` of `d3dx.ini` (`F9`) shows the game without mods while it is held, hunting or not. It hides them as `mods_key` does, see [mira.md](mira.md#hiding-the-mods).
* `wipe_user_config` (`Ctrl+Alt+F10`) deletes the saved settings of all mods, then reloads.
* Hunting, shader dumps and frame analysis keys do nothing.

The log's `BANNER` line says whether the texts were found in the installed WWMI version.

## Checks

`qaqr/tests/features.ps1` presses the keys and compares pictures (WARP, no game). `qaqr/tests/compat.ps1` renders the scaled outline shader and reads the result.
