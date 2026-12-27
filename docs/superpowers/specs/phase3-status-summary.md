# Phase 3 status: a match can be played through

Summary through Finding 210. Full evidence is in
`phase3-past-loading-screen-investigation.txt`.

## What works

- Every package the boot asks for loads, including the front end (Findings 191-193).
- The intro videos are decoded in turn, up to `BB_Bump_PressStart.wmv` (Finding 195).
- The game submits GPU commands for the whole run, including the textured quads that
  show the videos: about 17,450 `DRAW_INDX` packets in 50 s (Findings 198-204).
- The window shows the videos, the menus and the 3D arena (Findings 205-210).
- Keyboard, controller and scripted input. A scripted run plays a Last Man Standing match
  in The Broiler from boot to the score screen (Finding 209).
- Speed: 25 to 30 frames per second in the menus, 16 to 20 in the arena.
- No refused indirect calls, and memory use stays flat.

## What is broken or missing

- No sound.
- The arena is too slow.
- "Create Character" leaves an empty menu.
- Nobody is signed in, so the game says progress is not saved.
- Only one arena and one game mode have been tried. Real controllers are untested.

## What was wrong before

| Finding | Problem | Fix |
| --- | --- | --- |
| 191 | 205 of 580 file lookups failed | `host/xdvdfs.cpp` |
| 192 | Our placeholder was a one-second auto-quit | removed from `host/main.cpp` |
| 193 | 57 jump tables were recompiled wrongly | `tools/find_*switch*.cpp`, `config/BigBumpin.toml` |
| 194 | 3254 instructions were skipped | `tools/patch_recompiled.py`, `host/ppc_extra_ops.h` |
| 195 | Heap commits, thread suspension, memory compare | `host/kernel_impl.cpp` |
| 198 | GPU scratch registers not mirrored to memory | `host/gpu_state.cpp`, `host/gpu_trace.cpp` |
| 199 | Kernel events and semaphores did nothing | `host/kernel_impl.cpp` |
| 200 | Physical memory not visible at 0xC0000000 | `host/main.cpp` |
| 201 | Ring wrap, tile predication, extent events | `host/gpu_trace.cpp` |
| 202 | Old workarounds raced with the tiling worker | removed |
| 203 | GPU read pointer stored at the wrong address | `host/kernel_impl.cpp` |
| 204 | Guest memory never freed | `host/guest_heap.h` |
| 205-207 | Renderer could not draw textured or computed shaders | `host/gpu_renderer.mm`, `host/xenos_shader.cpp`, `host/xenos_texture.cpp` |
| 208 | Videos on the far plane failed the depth test | `host/xenos_shader.cpp` (workaround) |
| 209 | No controller | `host/input.mm` |
| 210 | Each frame waited for the GPU 67 times | `host/gpu_renderer.mm` |

## Corrections to earlier findings

- Findings 118 and 165-182 treat `field+76` as a loading threshold and
  `field+136` as "loading complete". They are an auto-quit time and "quit"
  (Finding 192). The image's own value, 0, is right.
- Finding 190: `obj+816` bit 0 is "a package load is in flight" (Finding 191).
- Event 0x1004 (Findings 183-189): the worker still waits on it for the whole run,
  and the game gets to the Press Start video anyway. It is not the blocker.

- Finding 196 (submission stops at 4.0 s) was a regression from Finding 195, and the
  workarounds of Findings 54, 61, 63 and 102 covered for Findings 198-203.

## Not implemented in the renderer

- Mip levels, 3D textures, and multisampling (4x surfaces are drawn at one sample).
- EDRAM shared by surfaces of different formats: each format has its own host texture.
- Gamma color targets, memory export, vertex fetches in pixel shaders.
- Resolved pixels are not visible to the CPU (Finding 210).
- Cube maps and shader loops are written but not known to be used by the game yet.

The renderer prints a `[gpu]` line the first time it meets something it cannot do.
