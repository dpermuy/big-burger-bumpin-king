# Handoff: Phase 3 (big-burger-bumpin-king)

Paste this into a new session started in the repo, or ask it to read this file.

## Read first

1. `docs/superpowers/specs/phase3-status-summary.md`
2. `docs/superpowers/specs/phase3-past-loading-screen-investigation.txt`, Findings 191-210

## Working with the project

- Build: `cmake --build build`. Tests: `ctest --test-dir build`.
- Run: `./build/BigBumpinHost --window --seconds 35` (the default is 10 seconds).
- `--screenshots DIR` saves the picture once per second, with or without `--window`.
  `--trace` writes every GPU packet to `gpu_trace.log` (about 3 MB per second).
- To reach a match without a window (menu timing varies a little between runs):
  `--seconds 75 --press "7:start,8:start,9:start,10:start,11:start,12:start,18:a,20:a,22:a,30:a,34:up,35:left,36:a,40:a,47:a,49:a,51:a,53-75:rt"`
- Never edit `private/ppc` by hand. Change the tools, `patches/` or `config/`, then
  run `tools/regenerate_ppc.sh` (10 s; a full rebuild takes 40 s).
- For temporary probes, define a guest function (`sub_XXXXXXXX`) in any host file and
  call its `__imp__` version from it. This needs no change to generated code.
- `sample <pid> 1` shows every guest thread's call stack.
- `timeout` is not installed on this Mac. lldb conditional breakpoints with
  `*(unsigned int*)$x0` do not fire here.
- The progress page is generated from the findings log on every push. A finding
  starts a paragraph with `Finding N: `, and its first sentence is the title. Run
  `python3 tools/generate_progress_dashboard.py` before a commit that changes the
  generated code: it updates `docs/recomp_stats.json`. New stages go in `MILESTONES`.

## The next step

In order of value:

1. Speed in the arena (16-20 frames per second). Every draw runs in all of the tiles,
   because `EVENT_WRITE_EXT` reports the whole screen. Fences wait for the GPU.
2. Sound. Nothing plays yet.
3. "Create Character" leaves an empty menu. Other arenas and modes are untried: watch for
   `[gpu]` lines there.

## Do not

- Commit temporary probes or test values.
- Trust a conclusion from before Finding 191 without checking it again. Those runs
  had skipped instructions, skipped switch cases and missing files.
