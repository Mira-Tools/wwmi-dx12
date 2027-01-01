# Memory: mod meshes, texture looks, the readback, what is kept per descriptor and per command

## Mod meshes

The buffers a mod ships in files (indices, positions, vectors, colours, texture coordinates, weights, shape keys) are in video memory only while its character is about. Before, every installed mod's were created when the inis loaded.

* The first draw of a character asks for its mod's buffers. A background thread reads the files, then the engine loads them between two frames, at most 24 MB a frame (a larger mod whole). Until they are in, the game's own draw shows, as it does for a mod's textures. With `tex_background=0` they load at the next frame.
* A character not drawn for 20 seconds counts as gone. Of those, 256 MB stay for a quick return and the longest unseen go first beyond that. While the add-on finds video memory short, 5 seconds are enough and nothing stays.
* F10 loads the mods on screen with the new inis, so they do not flash.
* Buffers a mod computes, copies or keeps in a pool are not touched, nor is anything of a mod with no mesh.

`Mod meshes in memory` in the `wwmi-dx12` window and in the performance report gives the number loaded, their size, and how often mods were loaded and let go. The log (Debug log on) has a `MODBUF` line for each.

`Mod buffers in video memory` still decides where loaded buffers are.

## Texture looks

`wwmi_dx12\cache\tex_look.bin`, and the file of looks the package ships, are read through a file mapping. The cells of a look, nearly all of the file, are read from the disk when a texture is compared and can be dropped by Windows at any time; the process keeps the index and the histograms.

The file is replaced while it is mapped, which NTFS allows. On a file system that refuses, the old one is moved to `tex_look.bin.old` first and deleted at the next start.

## The readback

Textures the add-on can only identify from a copy on the card use a buffer of 48 MB while the game loads. It goes after 30 seconds without use; the next one has 16 MB.

## Per descriptor and per command

Three kinds of records exist so often that their size counts. Look at the numbers again before adding a field:

| Record | How many | Bytes |
| --- | --- | --- |
| `FlatHeapMap::Slot` | every descriptor of every CBV/SRV/UAV heap of the game, half a million in the shader-visible one | 24 |
| `PagedViewMap::Rec` | every descriptor of a 4 KB page in which the game made a shader resource or unordered access view | 32 |
| `ObservedCommand` | every command of every script, 31,000 in a library of a hundred Mods | 112 |

Render target and depth views are not written down: no table of the game can point at one.

`frame_bench.ps1 -Memory` shows who holds what, see [frame-bench.md](frame-bench.md).

## Textures and buffers that are given up

A `[Resource]` that lets go of its texture or buffer is not the last to hold it: a copy command keeps the view it bound (`ResourceCopyOperation::cached_view`). `PortApi::ReleaseOldTextures` goes through the copies for those. It gets them from `CommandObserver::Copies`, because the engine forgets its lists of commands when a load is over.
