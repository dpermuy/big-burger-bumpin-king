# Phase 3 status: the game boots to its Press Start video

Summary through Finding 204. Full evidence is in
`phase3-past-loading-screen-investigation.txt`.

## What works

- Every package the boot asks for loads, including the front end (Findings 191-193).
- The intro videos are decoded in turn, up to `BB_Bump_PressStart.wmv` (Finding 195).
- The game submits GPU commands for the whole run, including the textured quads that
  show the videos: about 17,450 `DRAW_INDX` packets in 50 s (Findings 198-204).
- No refused indirect calls, and memory use stays flat.
- Rectangle lists render with correct corners (Findings 143-151). Indexed
  rectangle lists are implemented but untested (Findings 152-153).

## What is broken

The window does not show the videos yet. The draws reach the packet scanner, but the
renderer does not handle them: see the open questions.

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

## Corrections to earlier findings

- Findings 118 and 165-182 treat `field+76` as a loading threshold and
  `field+136` as "loading complete". They are an auto-quit time and "quit"
  (Finding 192). The image's own value, 0, is right.
- Finding 190: `obj+816` bit 0 is "a package load is in flight" (Finding 191).
- Event 0x1004 (Findings 183-189): the worker still waits on it for the whole run,
  and the game gets to the Press Start video anyway. It is not the blocker.

- Finding 196 (submission stops at 4.0 s) was a regression from Finding 195, and the
  workarounds of Findings 54, 61, 63 and 102 covered for Findings 198-203.

## Open questions

What the renderer needs before the videos appear:

1. `DRAW_INDX` (0x22), `IM_LOAD` (0x27) and `LOAD_ALU_CONSTANT` (0x2F).
2. Shader translation with constants, arithmetic and texture fetches.
3. Textures: the video frame is three planes (luma, two chroma).
4. Resolves: tiles are drawn to EDRAM and copied out with a rectangle draw.
