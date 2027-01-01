# Loading the scripts

`ReloadConfig` is the engine's; what it keeps and what it lets go is described in its `qaqr/docs/performance.md`. This is what the add-on does around it, in `PortApi::FrameDriverConfig`.

## The text of the scripts

The engine releases the lines of the scripts once it has parsed them. The add-on builds the Mods from the same lines, when the reload is over: `port_ini.cpp` takes them over at that point (`Mira::Match::Keep`), and lets them go after the parse observer, `BuildModSet`, is done. So:

* `PortApi::ForEachSectionKey`, `ForEachSectionLine` and `SectionFolder` answer in the parse observer and in what it calls, and nowhere else.
* What is asked while the game runs is taken out of the lines before they go (`Kept` in `port_ini.cpp`): the scripts and their namespaces, the file of a `[CustomShader]`, the sections with a condition on a shader.
* `PortApi::GetSectionValue` is for global sections such as `[Rendering]`, which stay.

At the start of the game `LoadConfigFile` runs without a release, before any Mod is known; the first `ReloadConfig` follows a moment later.

## Conditions and expressions

The engine turns every expression into steps after its optimiser is done with it, and nothing can be read from those. The add-on remembers which texture a section chose as long as nothing changed that the choice depends on, so it has to know the variables: every command notes those of its condition right before (`ObservedCommand::seal`, `CommandObserver::Reads`).

## What is remembered of the engine's maps

| What | Where | Until |
| --- | --- | --- |
| The section, filter index and textures of a shader | `HackerContext::ShaderRecord`, which is the handle the engine knows the shader by | `ShaderMapsChanged()`: call it after changing `mShaderOverrideMap` or adding to `mShaderBindingsCache` |
| Whether a resource is one of the game's, and its hash | `HackerContext::FindTextureOverrides` | `ResourceGeneration()`: a resource was added to `mResources` (`HandleInfoOf` in `port_publish.cpp`) |
| The vertex buffers, views and constants a list has read | the engine's `SlotCache` | the end of the list. What binds past the engine empties it or tells it: `SetViaTarget`, `PushGameVertexBuffer` |

## Finding sections

`NamesNow` in `port_parse_index.cpp` has the names of all sections sorted by the hash of their namespace, and of their last two parts. Building a Mod, and switching one off, asks for a dozen of them by name; going through all of them each time took most of the load of a large library.

## Shaders

`cache_shaders` is off in WWMI's `d3dx.ini`, so every reload compiled the HLSL of every `[CustomShader]` again. `PortD3DCompile` keeps what the last load used, by source, defines and flags. A file that changed is another source; one with an `#include` is always compiled.

## Measuring

`frame_bench.ps1 -Library`, see [frame-bench.md](frame-bench.md).
