<p align="center">
  <img src=".github/mira.svg" alt="wwmi-dx12 图标" width="144" />
</p>

<h1 align="center">wwmi-dx12</h1>

<p align="center">
  让《鸣潮》在 DirectX 12 模式下通过 ReShade <a href="qaqr/shaders.md">加载现有的 WWMI Mod</a>。
</p>

---

<h1 align="center">wwmi-dx12</h1>

<h4 align="center">WWMI mods for Wuthering Waves in DirectX 12</h4>

A [ReShade](https://reshade.me) add-on that runs the [WWMI](https://github.com/SpectrumQT/WWMI-Package)
engine with the game in **DirectX 12**, on the WWMI folder and mods you already have.

## Disclaimers

- **Beta** - Expect rough edges and please report them.
- **Honesty** - An 8-month, hand-shoveled AI slop project. Tested only on a 12th-gen Intel CPU with an
  NVIDIA RTX 40-series GPU; yours is the next test.
- **Paranoia** - Not code-signed, so a picky antivirus may complain. The source is on GitHub.

## What it can do

- **Textures** - texture overrides, also when the game's texture is not the one the mod was made for: a
  lower-resolution streamed copy, the UHD resources, or a texture a client update re-encoded. Each is
  matched to the mod's texture by its lower mips, by how it looks, or by where it is drawn on the
  character (see Texture matches). If a mod's textures are missing, open that character's screen once:
  the match is learned there and kept
- **Meshes** - mesh replacement on merged skeletons; several mods on one mesh (a body mod and a face mod)
  all draw, as on DX11
- **UI mods** - loading screens, team-screen backgrounds and portraits, skills-tab art, icons, cards,
  menus and mouse cursors, with their hotkeys, timers and screen flags
- **Texture filters** - mods made with WWMI 1.2.2's texture method, which pick the game's textures by how
  they look (`[Filter]` sections with `match_dhash`), get their textures as on DX11 (window option, on by
  default)
- **Mods made for DX11 shaders** - mods that name the game's DX11 pixel shaders work for the characters
  the built-in shader list covers; a `wwmi_dx12\pairs\*.shaderpairs` file adds more
- **Copies of a character** - two copies of one modded character at once (an idle pose, an ult's clone) each
  keep their own skeleton instead of mixing as on DX11; tested on two characters, and with a mod that keeps
  one skeleton per copy
- **Shape keys**
- **RabbitFX**
- **Matcap shader mods** - oil, wet and shine effects work on DX12, those made with KatTheDev's KatFXMatcap
  in particular; they can follow rain and water (beta)
- **Decensor**
- **Hide UID** - your player number hidden at the bottom right, in the Esc menu, in the Friends list and in
  cutscenes (window option, off by default)
- **Frame generation** - modded characters and generated frames together
- **Mod logic** - hosts the XXMI fork of 3dmigoto: a mod's ini logic, toggles and keys run as written
- **Same WWMI, same mods** - your WWMI and `Mods` folders as they are, nested folders included, nothing
  to convert
- **Some mods broken on DX11 work here**
- **DirectX 11 untouched** - XXMI works as before; the add-on sleeps whenever the game runs DX11
- **Other ReShade add-ons** - may work alongside; RenoDX is confirmed
- **One-click launcher** and a **one-setting debug log** for bug reports
- **Performance report** - what the add-on costs, live or as a 10-second report to send with a slowdown
- **Stops instead of freezing** - if the add-on hits an error, it switches itself off until the game
  restarts and says so, instead of taking the game down

## What it can't do yet

- **Ray tracing** - with it on, the add-on switches itself off and says so. An option (Beta features) keeps
  the mods going that change textures or the interface and bring no mesh of their own

## Why DirectX 12

- **Frame generation** exists only in DirectX 12.
- **The engine may move on** - leaks hint at Unreal Engine 5 work in the game's beta, though Kuro has
  said a full move is hard. Whether DirectX 11 would survive one is unknown; if not, this is how mods
  survive.
- **Ray tracing** is DirectX 12 only too, and next on the list.

## Installation

`<Win64>` is the game's `Wuthering Waves Game\Client\Binaries\Win64`.

1. Windows 10/11 x64. Have [WWMI](https://github.com/SpectrumQT/WWMI-Package) through [XXMI Launcher](https://github.com/SpectrumQT/XXMI-Launcher) or standalone (a
   folder with `d3dx.ini`, `Core\WWMI\`, `Mods\`), and check your mods in DX11.
2. Recommended: start the game once in DirectX 12 through the official launcher, without ReShade, so it
   compiles its shaders.
3. Install [ReShade](https://reshade.me) 6.8.0 or newer **with full add-on support** (the standard build does not load add-ons) for
   `Client-Win64-Shipping.exe`, DirectX 10/11/12. It stays as `dxgi.dll`; XXMI runs fine with it.
4. Unzip the [latest release](https://github.com/lekarsenten/wwmi-dx12/releases/latest) into `<Win64>`.
   With `[ADDON] AddonPath` set in `ReShade.ini`, `wwmi_dx12.addon64` must be in that folder: the launcher
   copies it there (by hand: copy it yourself). The `wwmi_dx12\` folder can stay in `<Win64>`.
5. Start the game in DirectX 12, either way:
   - **Easy:** double-click `wwmi_dx12_launch.bat`. It finds your WWMI folder (or asks), saves it in
     `wwmi_dx12.ini`, writes the settings mods need into `Engine.ini` and `UserEngine.ini` and starts DX12.
     It shows the add-on, WWMI and ReShade versions and both folders first; the arrow keys pick the graphics
     files (UHD, HD, SD), any other key starts the game.
   - **By hand:** copy `wwmi_dx12.ini.seed` to `wwmi_dx12.ini` and set `wwmi_dir` in it once, choose
     DirectX 12 in the game's settings and start the game as usual. XXMI Launcher already writes these lines when it starts WWMI; if mod
     textures, or whole characters at a distance, stay vanilla, add them (see What it changes) or run the
     bat once.

To update, unzip over the old files. The package has no `wwmi_dx12.ini`, so your settings stay; a new
install gets one from `wwmi_dx12.ini.seed`, which the launcher copies when there is none.

**Checklist** (Windows may hide `.dll`): `<Win64>` holds `dxgi.dll` (ReShade), `wwmi_dx12.addon64`, the
`wwmi_dx12` folder with `IbVbHash.cso` and `dxc`, and the launcher files. In game, Home opens ReShade
with a `wwmi-dx12` window showing "Active mods" above 0.

## Known Issues

- After adding or changing a mod, press F10 (or restart the game)
- Decensor and RabbitFX mods prepare shaders on first sight (one-time stutter, saved for next launch)

## Mod Installation

1. Extract the mod's archive into the `Mods` folder of your WWMI folder (one folder for DX11 and DX12).
2. Check it in DX11 if it looks wrong here.

## Hotkeys

- `[Home]` - ReShade, with the `wwmi-dx12` window
- `[F6]` - turn the add-on off and on
- `[F9]`, held - the game without mods (`show_original` in `d3dx.ini`)
- `[F10]` - reload mods
- `[Ctrl]+[Alt]+[F10]` - reset the mods' saved settings, then reload
- `[F12]`, `[Ctrl]+[F12]` - WWMI's user guide and its guide for mod developers, with what applies here
- `[Alt]+[F12]` - WWMI's 0.6.X Compatibility Mode; `[X]` - hide WWMI's messages
- Keys a mod defines work as in DX11. Hunting mode is not here: its keys do nothing.

## For tools and mod authors

What the engine offers beyond WWMI works here as on DirectX 11. The settings files go next to `d3dx.ini`, none is
needed, and what is not used costs nothing. [mira.md](qaqr/docs/mira.md) says what is different on DirectX 12.

| | |
|---|---|
| [Control channel](https://github.com/Mira-Tools/XXMI-Libs-Package/blob/master/qaqr/docs/control.md) | a pipe for a program beside the game: list and press a mod's keys, set its variables, hide the mods, reload, apply changed settings files, and see which sections match |
| [Options and keys](https://github.com/Mira-Tools/XXMI-Libs-Package/blob/master/qaqr/docs/options.md) | `mira-options.ini` and `mira-binds.ini`: a key that hides the mods, other keys for what a mod binds |
| [Animations](https://github.com/Mira-Tools/XXMI-Libs-Package/blob/master/qaqr/docs/animation.md) | sections that move a mod's variables over time |
| [New hashes](https://github.com/Mira-Tools/XXMI-Libs-Package/blob/master/qaqr/docs/match.md) | after a game update, a mesh that was exported again is found by its parts and its bones, and the mod goes on |
| [Free camera](https://github.com/Mira-Tools/XXMI-Libs-Package/blob/master/qaqr/docs/camera.md) | `mira-camera.ini`: fly with the keys and the mouse to itself, orbit, zoom, play a path, keep characters whole up close or still in their pose |
| [Sounds and videos](https://github.com/Mira-Tools/XXMI-Libs-Package/blob/master/qaqr/docs/media.md) | `type = Audio` and `type = Video` |
| [Motions](https://github.com/Mira-Tools/XXMI-Libs-Package/blob/master/qaqr/docs/motion.md) | `mira-stage.ini`: the characters on screen dance to MikuMikuDance motions, with camera and music |

## The wwmi-dx12 window

Hover over a setting in the window for more about it, where available.

| Control | |
|---|---|
| Disable addon (F6) | all mod work off, to compare |
| Debug log | Off, On, or On with GPU crash details. On writes `<Win64>\wwmi_dx12_addon.log`. With GPU crash details, a GPU crash also names where the GPU stopped: that costs some performance and starts with the next game start. Off by default, saved to `wwmi_dx12.ini` |
| Decensor | saved to `wwmi_dx12.ini` |
| Hide UID, coordinates and time | hides your player number (bottom right, Esc menu, Friends list, in-engine cutscenes and dialogues) and the coordinates and time (bottom left); off by default, saved to `wwmi_dx12.ini` |
| Hide character outlines | the game's outline around characters, modded ones too, not drawn; off by default, saved to `wwmi_dx12.ini` |
| Character outline width | that outline thinner or wider, 25 to 300 % of the game's own (100 %, the default); saved to `wwmi_dx12.ini` as `outline_width` |
| Hide the game's interface | for screenshots, until switched off, `[Escape]` or the end of the game. The key below it does the same: a letter, a digit, F1 to F24 or a `VK_` name, none by default, saved to `wwmi_dx12.ini` as `hud_key` |
| Load mod textures and shaders in the background | on (default): no stutter when a mod appears; its textures and changed shaders show a moment later. Off: they show from the first frame, after a short pause |
| Mod texture budget | Balanced (default): mod textures stay within the video memory the game leaves free, and a share of it stays free for the game first (the next row); when it runs short, those not on screen go to a lower size, the least used first, then out, and come back when shown again. Mods first: the same, without that share. A size (1024, 512, 256 or 128 MB) also caps each mod, for cards with little video memory. Original never changes a texture. Saved to `wwmi_dx12.ini` |
| Vanilla share of video memory | shown with Balanced: the share kept free for the game's own textures and buffers, 10 to 80 %, 50 by default. Saved to `wwmi_dx12.ini` |
| Mod textures follow the game's distance sizes | experimental, off by default: where the game draws a character's own texture at a lower size, as it does further from the camera, the mod's texture goes down as many sizes, and back up with the game's. Saves video memory. Needs Balanced, Mods first or a size above. Saved to `wwmi_dx12.ini` |
| Largest side of a mod texture | off by default; 4096, 2048, 1024 or 512: larger mod textures load from a smaller size stored in their file. Less video memory and faster loading. A file without smaller sizes loads whole. Takes effect after F10, saved to `wwmi_dx12.ini` as `tex_max_size` |
| Load equal mod textures once | on by default: textures with the same file take video memory once (see [memory.md](qaqr/docs/memory.md)). Takes effect after F10, saved to `wwmi_dx12.ini` as `tex_share` |
| Smaller sizes for mod textures without them | off by default: most mod textures come in one size, which flickers and glitters at a distance. On: the add-on makes the smaller sizes on the graphics card while you play, for textures on screen. Distant characters look calmer and smoother; up close nothing changes. They take a third more video memory, are made only while there is room, and go first when it runs short (see [memory.md](qaqr/docs/memory.md#smaller-levels)). Saved to `wwmi_dx12.ini` as `tex_mips` |
| Match textures by look | on by default (see Texture matches); saved to `wwmi_dx12.ini` |
| Texture match cache | on by default; off: no texture matches are learned, read or saved (see Texture matches) |
| Mod buffers in video memory | on by default (faster); saved to `wwmi_dx12.ini` |
| dHash texture filters (WWMI 1.2.2) | on by default: mods made with WWMI 1.2.2's texture filters get their textures; off: those mods keep the game's textures. Saved to `wwmi_dx12.ini` |
| Background work at low priority | on by default: shader patching, texture matching and the outline check give way to the game's threads, for fewer stutters when new enemies or effects appear; their results arrive a little later. Saved to `wwmi_dx12.ini` |
| Clear caches at next launch | rebuilds saved shader patches and the texture matches learned in play; the shipped matches are taken in again. Try it if mods look wrong after an update |
| Mod textures with ray tracing on (Beta features) | off by default: with ray tracing on, all mods are off until the game restarts. On: only mods that bring a mesh are, with their textures and shape keys; the others go on. Reflections may show the game's own textures. Saved to `wwmi_dx12.ini` as `rt_textures` |
| Local character lighting (Beta features) | beta, off by default: lamps, lanterns, spotlights and fires light characters as they light the scenery around them; ray tracing is not needed. Characters don't cast shadows from these lamps. Local lighting brightness, shown while it is on, sets how strong (100% by default). Saved to `wwmi_dx12.ini` |
| Matcap mods follow rain and water (Beta features) | beta, off by default: matcap mods (oil, wet looks) show only in rain and while moving through water or floating, and fade out after. Weather transition (1 to 180 s, 60 by default) sets how long the look takes to come with rain and to go. Saved to `wwmi_dx12.ini` |
| Mods that change game shaders (Beta features) | in progress, off by default: applies mods that change the game's own shaders (ShaderRegex). Turn it on at your own risk; it can cost some FPS. Saved to `wwmi_dx12.ini` |
| Take back wrong texture matches named by the addon's update | on by default: texture matches that earlier shipped matches put in your cache, and that this release names as wrong, are taken out; a backup is kept. Off: at the next game start the cache goes back to how it was before. Saved to `wwmi_dx12.ini` |
| Reload mods (F10) | reads every mod's ini again, after adding or changing a mod |
| Performance monitor | what the add-on costs in processor and graphics card time, live |
| Save a 10 s report | writes `<Win64>\wwmi_dx12_perf_<date>_<time>.txt`; send it with a slowdown report |

## Texture matches

The game often draws a texture under a hash no mod lists: a lower-resolution copy at a distance, the UHD
resources' re-encoded textures, or a texture a client update changed. The add-on matches such a texture
to the one the mod was made for:

- **By its mips** - a lower mip of a known texture is the same image, a proven match. Learned the first
  time both load (a character's screen loads them).
- **By its look** - a visual fingerprint of five small patches, compared with a histogram and SSIM
  (structural similarity) against fingerprints taken from the HD textures.
- **By its place** - the HD character gallery was sampled for which texture each character draws where;
  a texture drawn in the same place is matched to it.

Matches are kept in `<Win64>\wwmi_dx12\cache` (`lod_tex_cache.lodcache`, `tex_look.bin`). The package
brings what was already learned in `<Win64>\wwmi_dx12\texture_matches` (`lods.lodcache` and
`looks.texlook`), taken in at the first start and again after **Clear caches at next launch**.

- **Sharing** - any other `.lodcache` file put in that folder is taken in at the next start, then renamed
  `DISABLED_<date>_<name>`. Only proven matches are taken; where one disagrees with yours, yours stays, or
  the copy is left vanilla rather than risk the wrong texture. To pass yours on, send
  `lod_tex_cache.lodcache` under another name (the receiver already has a file by that name).
- **Turning it off** - untick **Texture match cache**: nothing is learned, read or saved, and distant
  copies stay vanilla.
- **Match textures by look** (window option, on by default) - matches by look or by place, which can't be
  proven from the game's data. Untick it if a texture looks wrong: only proven matches are used then, and
  UHD textures mostly stay vanilla.

## Performance

- On par with standard WWMI, a bit better in 1% lows, though not compared extensively.
- The add-on does on the CPU, per modded draw, what WWMI does in DX11's driver hooks, plus each mod's
  ini logic. That is close to what the approach allows: don't expect big gains later.

## Plans

- **Ray tracing**, next.
- **Performance** - less CPU work per modded draw.
- **Easier setup** - a streamlined install and a better launcher.
- **Shared texture matches** - an automatically updated seed of learned texture matches, so mods look
  right on first launch. Sharing a file by hand works already (see Texture matches).
- **EFMI-DX12** - XXMI's EFMI mods for Arknights: Endfield in DirectX 12.

## Reporting a problem

1. Set **Debug log** to On (or `debug = 1` in `wwmi_dx12.ini` to log from the start).
2. Make the problem happen, close the game, copy `<Win64>\wwmi_dx12_addon.log` (and
   `wwmi_dx12_crash.log`) **before the next launch**, which starts a new log.
3. For a slowdown, also save a performance report where it happens (**Save a 10 s report**) and send
   the `wwmi_dx12_perf_*.txt` file with the logs.
4. For a GPU crash ("device removed", "device hung"), send `wwmi_dx12_gpu_crash_<date>_<time>.log`:
   it is written at every setting and kept. To have it name where the GPU stopped, set **Debug log** to
   On, with GPU crash details (`debug = 2`), restart the game and make it happen again.
5. Send them with what went wrong, which mods were on screen, whether they work in DX11, and your GPU:
   a [GitHub issue](https://github.com/lekarsenten/wwmi-dx12/issues), or a DM or comment on the mod's
   GameBanana page. The log names folders on your PC.

## What it changes

- `Engine.ini`, `[SystemSettings]`: `r.TextureStreaming=1`, `r.Streaming.FullyLoadUsedTextures=1`,
  `r.Streaming.Boost=30`, `r.Streaming.MinBoost=30`, `r.Streaming.HLODStrategy=2`, `r.MipMapLODBias=-1`,
  so mod textures match at full resolution. The launcher keeps the file read-only for the first minute
  of a launch (the game rewrites it at start-up), then writable again.
- `Client\Config\UserEngine.ini`, `[ConsoleVariables]`: `r.Kuro.SkeletalMesh.DistanceLODBaseFOV=165`, as
  XXMI Launcher sets it, so characters keep the model mods replace out to the farthest camera.
- In `<Win64>\wwmi_dx12\cache`: learned texture matches and patched shaders.
- In your WWMI folder: only `d3dx_user.ini` (as in DX11). Mods are only read.
- The launcher stops on a `dxgi.dll` that is not ReShade.
- The launcher reads this project's public release list from GitHub (`api.github.com`). When a newer
  release is out it shows a "Please update" line and what is new; with no connection it shows nothing.
- **Uninstall:** delete everything starting with `wwmi_dx12` in `<Win64>` (the `wwmi_dx12` folder holds
  the caches); ReShade if nothing else uses it; optionally the `Engine.ini` and `UserEngine.ini` lines.

## Building

Visual Studio 2022 or later (C++ desktop, Windows SDK). `git clone --recurse-submodules`, open
`wwmi-dx12.sln`, pick Release x64 and build (F6); or
`msbuild wwmi-dx12.sln /p:Configuration=Release /p:Platform=x64`. The add-on's shaders build with it. The
output is `build_addon\wwmi_dx12.addon64`.

`msbuild package.proj` builds the same and packs the release zip into `build_addon\release\`.

Decensor and RabbitFX also need `dxcompiler.dll` (1.8.2502 or newer) at run time, in `<Win64>\wwmi_dx12\dxc\`:
copy it there from `third_party\dxc\bin\x64` (a
[DirectXShaderCompiler release](https://github.com/microsoft/DirectXShaderCompiler/releases), unmodified).

## Resources

- [WWMI](https://github.com/SpectrumQT/WWMI-Package) · [XXMI Launcher](https://github.com/SpectrumQT/XXMI-Launcher) ·
  [WWMI Tools](https://github.com/SpectrumQT/WWMI-Tools)
- [WuWa mods on GameBanana](https://gamebanana.com/games/20357) · [Discord](https://discord.com/invite/agmg)

## Built on

The work wwmi-dx12 is built from and runs:

- Chiri, [Bo3b](https://github.com/bo3b), [DarkStarSword](https://github.com/DarkStarSword) - original 3dmigoto
- [SilentNightSound](https://gamebanana.com/members/2176153) - the 3dmigoto fork, initial WuWa research
- [Nurarihyon](https://gamebanana.com/members/2841781) - XXMI DLL code
- [SpectrumQT](https://gamebanana.com/members/2837527), [SinsOfSeven](https://gamebanana.com/members/2823441) - WWMI
- [caverabbit](https://gamebanana.com/members/2987570) - RabbitFX
- [crosire](https://github.com/crosire) - ReShade and its add-on API

**Mod authors:** [Actice](https://gamebanana.com/members/3279260), [ahuang](https://gamebanana.com/members/2623583), [Ander001](https://gamebanana.com/members/2872805), [Apoc23](https://gamebanana.com/members/2844846), [astrais](https://gamebanana.com/members/3591617), [ganyu520](https://gamebanana.com/members/2503894), [Hua-Hua](https://gamebanana.com/members/5335246), [HuiYoo](https://gamebanana.com/members/4301549), [kongxinrumeng](https://gamebanana.com/members/2437196), [MochiDauXanh](https://gamebanana.com/members/3249732), [monsoon04](https://gamebanana.com/members/2288970), [Morning_Star](https://gamebanana.com/members/2798606), [xucaikui](https://gamebanana.com/members/3720155), [Zlevir](https://gamebanana.com/members/2694449)

Thanks to everyone credited by [WWMI](https://github.com/SpectrumQT/WWMI-Package#credits), whose work this builds on.

## License

GPLv3 (`wwmi_dx12\LICENSE`). Contains 3Dmigoto (XXMI fork) code, GPL-3.0. Third-party notices:
`wwmi_dx12\THIRD-PARTY-NOTICES.md`, licence texts in `wwmi_dx12\licenses`.
