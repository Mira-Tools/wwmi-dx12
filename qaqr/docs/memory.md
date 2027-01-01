# Memory: mod meshes, equal textures, smaller levels, texture looks, the readback, what is kept per descriptor and per command

## Mod meshes

The buffers a mod ships in files (indices, positions, vectors, colours, texture coordinates, weights, shape keys) are in video memory only while its character is about. Before, every installed mod's were created when the inis loaded.

* The first draw of a character asks for its mod's buffers. A background thread reads the files, then the engine loads them between two frames, at most 24 MB a frame (a larger mod whole). Until they are in, the game's own draw shows, as it does for a mod's textures. With `tex_background=0` they load at the next frame.
* A character not drawn for 20 seconds counts as gone. Of those, 256 MB stay for a quick return and the longest unseen go first beyond that. While the add-on finds video memory short, 5 seconds are enough and nothing stays.
* F10 loads the mods on screen with the new inis, so they do not flash.
* Buffers a mod computes, copies or keeps in a pool are not touched, nor is anything of a mod with no mesh.

`Mod meshes in memory` in the `wwmi-dx12` window and in the performance report gives the number loaded, their size, and how often mods were loaded and let go. The log (Debug log on) has a `MODBUF` line for each.

`Mod buffers in video memory` still decides where loaded buffers are.

## Equal textures

Many mods ship one texture under several names. `[Resource]`s whose `.dds` files are the same byte for byte, and that load them the same way (`color_space`, flags, `tex_max_size`), hold one texture, also across mods. It is uploaded once.

* The background thread that loads textures compares them. Only files of one size are looked at, 64 small pieces of each tell nearly all of those apart, and the rest is compared whole with the one that is loaded. What a file was the same as is remembered until it is written to, so after F10 none is compared again and the copies are not read.
* A shared texture is one texture to the texture budget. It goes down a size or out only when none of its `[Resource]`s is on screen, or as far as the one that needs the most allows, and for all of them at once. With a size as budget it counts for each mod, and the mod that has room for it decides.
* Not shared: what a script or a pool writes into, what a shader can write into, and what a compute shader or a copy reads before the background thread had it. Nor is anything with `tex_background=0`, where the engine loads textures itself, or with `share_duplicate_resources = 0` in `d3dx.ini`.
* When a file cannot be compared its `[Resource]` loads a texture of its own, as all do with `tex_share=0` in `wwmi_dx12.ini`. The setting takes effect after F10.

`Equal mod textures` in the `wwmi-dx12` window and in the performance report says how many `[Resource]`s were loaded as how many textures, and the video memory that saves now. The log's `TEXDEFER` lines count those that got a texture loaded before.

## Smaller levels

With `tex_mips=1` in `wwmi_dx12.ini` (`Smaller sizes for mod textures without them` in the window, A56; off by default), a mod texture whose file has one level gets all the others. Without them the graphics card picks one texel of many for a distant pixel, which flickers as anything moves. The files are not touched and nothing is written to the disk.

* Who gets them: BC7, BC1, BC3, BC4 and BC5 (`UNORM`) textures of one level, whole blocks and at least 256 texels on the short side, drawn in the last two seconds, the largest first. Not: a texture that a script, a pool or a shader writes into; one whose file has more than one level, even if not all; one that stands only for textures of the game that have one level themselves, as ramps and masks read by number do. Where the game's own texture has several levels, its sampler and its shader use them, and the same sampler and shader read the mod's.
* How: the largest level is copied byte for byte. Every other one is an average of it, of the light where the format is sRGB, and is encoded once: no level is made from an encoded one. BC7 uses modes 5 and 6, whichever is nearer in a block. `tex_mips_us` is the time the card may spend on it in a frame, 700 microseconds by default; the add-on measures how far it gets in that. The processor never waits for the card. The texture shows as it is until all its levels are there, then is replaced at once, for every `[Resource]` that shares it.
* Quality: the card compares the levels with the averages they were made from, over the blocks that are not of one colour. Below 30 dB in colour or in alpha the texture keeps its one level (`came out at` in the log) and is not tried again until its file changes.
* Memory: a third more for each. They are made while a tenth of the video memory that Windows gives the game stays free beyond them, with the game at its peak of the last ten seconds, or at the vanilla share if that is more; and not within 30 seconds of a shortage. With a size as budget they take only what the mod's textures leave of it, and never make one smaller.
* Short of memory: a texture with levels goes down by losing its largest, which copies the others and encodes nothing. It goes before others that were unseen as long. On screen, levels made here go first if that is enough; if not, the largest textures lose their largest level. Without a budget (`Original`) the levels made here go and the textures stay.
* Back up: the larger level is only in the file, so the texture is read again and its levels are made again before it shows. Keeping the small ones in system memory would save 0.15 to 1.7 ms of the card for a texture (2048 to 8192 on an RTX 5080), and the 4 to 64 MB of the largest have to be read anyway.
* F10: a texture with all its levels stays over the reload and goes to the `[Resource]`s that ask for the same file, if that was not written to: it is neither read nor made again. What nobody asks for within ten seconds goes. This needs `tex_share`; without it they are made again.

The window and the performance report say for how many textures levels were made, how many have them now and what those take, and how many of these are without their largest and what that saves. The log has a `TEXMIPS` line for each batch and `TEXREPL` lines with the result and the card's time.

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
