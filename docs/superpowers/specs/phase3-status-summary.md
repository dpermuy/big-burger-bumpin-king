# Phase 3 status: the game boots to its Press Start video

Summary through Finding 196. Full evidence is in
`phase3-past-loading-screen-investigation.txt`.

## What works

- Every package the boot asks for loads, including the front end (Findings 191-193).
- The intro videos are decoded in turn, up to `BB_Bump_PressStart.wmv` (Finding 195).
- The frame loop keeps running: 910 presents in 35 s, no refused indirect calls.
- Rectangle lists render with correct corners (Findings 143-151). Indexed
  rectangle lists are implemented but untested (Findings 152-153).

## What is broken

The window does not show the videos. The game stops submitting GPU commands at
4.0 s, while it keeps presenting (Finding 196). The cause is not known.

## What was wrong before

| Finding | Problem | Fix |
| --- | --- | --- |
| 191 | 205 of 580 file lookups failed | `host/xdvdfs.cpp` |
| 192 | Our placeholder was a one-second auto-quit | removed from `host/main.cpp` |
| 193 | 57 jump tables were recompiled wrongly | `tools/find_*switch*.cpp`, `config/BigBumpin.toml` |
| 194 | 3254 instructions were skipped | `tools/patch_recompiled.py`, `host/ppc_extra_ops.h` |
| 195 | Heap commits, thread suspension, memory compare | `host/kernel_impl.cpp` |

## Corrections to earlier findings

- Findings 118 and 165-182 treat `field+76` as a loading threshold and
  `field+136` as "loading complete". They are an auto-quit time and "quit"
  (Finding 192). The image's own value, 0, is right.
- Finding 190: `obj+816` bit 0 is "a package load is in flight" (Finding 191).
- Event 0x1004 (Findings 183-189): the worker still waits on it for the whole run,
  and the game gets to the Press Start video anyway. It is not the blocker.

## Open questions

1. Why the ring is no longer kicked after 4.0 s (Finding 196).
2. Whether the overrides in `host/game_overrides.cpp` are still needed.
3. How the videos are drawn: textures are not implemented in the renderer.
