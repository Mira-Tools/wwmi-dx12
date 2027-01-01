# What a draw of a character costs

A draw that a Mod replaces runs the Mod's section: a hundred commands or so, most of them cheap, around one or more draws of its own. `frame_bench.ps1 -Sample` shows where the time goes, as a call tree, by object file and, if a `.pdb` lies beside the `.map`, by line (see [frame-bench.md](frame-bench.md)). No part stands out. By object file on WARP, a third is the engine running the script with what watches its commands, a fifth the D3D11 objects it runs on (`migoto/dx12_*`) and what is published to them, a quarter the add-on's own work before and after the section, and the rest Direct3D, ReShade, the heap and the C runtime.

So what counts is that nothing is done twice. What is remembered between draws, and until when:

| What | Where | Until |
| --- | --- | --- |
| The section of a Mod's component | `PortApi::NamedSection`, held by the set of Mods | `LoadGeneration()` moves on |
| That a command is nothing to the observer of a draw's section (`PortRunSection`): no RabbitFX, no geometry bind | `ObservedCommand::unheard`, a bit with the command | the scripts are loaded anew and the commands made again. A command whose target is an element of a pool is asked every time |
| What a dispatch of a `[CustomShader]` binds: root signature and pipeline | `ShaderCode::dispatch_root`, `dispatch_pipeline` | the shader goes; neither is ever freed |
| The size and the address of a buffer | `WrapResource::Buffer` | one of ours: never changes. The game's: `Repointed()`, whenever the wrapper is pointed at another |
| The states of our buffers in a list, the barriers it owes and the constants copied for it | `ListPort`, a record per command list | the list is reset or closed. A list is recorded by one thread at a time, so nothing is locked |
| Which slots this frame's draws read as they were and which got a texture | `FrameSlots` in `section_ps_stamp.h` | the next frame: records of an older one count as none |
| ... and that this thread wrote the same ones down for the draw before | `NoteReads`, for one pipeline, layout and set of tables | the next frame, or a draw with any other |
| The format a view was made with | `DescriptorShadow::ViewFormat` | another view is made at the handle (`PagedViewMap::made_at`) |
| The buffer an address lies in | `ResourceTracker::Holding`, 512 per thread | a buffer comes or goes in the same 16 MB of addresses. Streaming elsewhere leaves it alone |

A check that is missed shows in different ways. A stale `NamedSection` or `unheard` would run or skip the wrong commands after F10, which `mira.ps1 -Part scripts` covers with its loads of changing length. A buffer size kept too long gives a view that ends early or is refused by the debug layer. A stale `Holding` names a freed resource.

## The slots of a section

The engine keeps what it read and wrote of the slots in its `SlotCache`. A section's list and its `post` list run in one scope of it, as they do in the engine's own draw hooks: `RunSectionThenPost` ends the scope after the second. Whoever binds past the engine in between empties it first (`PastSlotCache` in `port_publish.cpp`).

`this =` is told from `ps-tN =` by the write counter of the slots: what was written between a `this =` and the next command is its own. `PipeState::srv_written` has the last 64 writes, so the others are not gone through.

What a list needs put back after a dispatch in the middle of it (heaps, tables, the pipeline) is gathered when the first dispatch is issued. Most sections issue none.

## The lock

The engine is written for one thread. The game records the passes of a character on several, so their sections wait for each other at `PortApi::EngineLock`, an `EngineMutex`. It is held for about ten microseconds, which is less than a thread needs to go to sleep and be woken: a thread that finds it taken looks again for some tens of microseconds before it sleeps. With the system's lock, three threads that record 90 draws needed longer than one.

Work that needs neither the engine nor its slots belongs in front of it (`StampClaimedTextures`, `ClaimDraw`). `--char-threads 3` of the bench shows what waiting costs: `char_draw_wall_ns` beside `char_draw_ns`.
