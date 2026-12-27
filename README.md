# Big Bumpin' recompiled

A static recompilation of the Xbox 360 game *Big Bumpin'* to native code, built with
[XenonRecomp](https://github.com/hedge-dev/XenonRecomp). It boots, shows its
menus and runs a match, without sound so far: see the [progress page](https://dpermuy.github.io/big-burger-bumpin-king/) and
[the current status](docs/superpowers/specs/phase3-status-summary.md).

No game files are included. You need your own copy of the disc.

## Build (macOS)

Needs CMake, Ninja and Homebrew LLVM.

1. `git submodule update --init --recursive`
2. Put the disc image in the repository root as `Big Bumpin' (USA).iso`, and its
   `default.xex` in `private/`.
3. `cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=$(brew --prefix llvm)/bin/clang -DCMAKE_CXX_COMPILER=$(brew --prefix llvm)/bin/clang++`
4. `tools/regenerate_ppc.sh` generates the C++ code in `private/ppc`.
5. `cmake --build build`

Run with `./build/BigBumpinHost --window --seconds 600`; it stops after that many seconds. Add `--screenshots DIR` to save the
picture once per second.

The keyboard works while the game window is in front:

| Key | Controller | Use |
|---|---|---|
| W A S D | left stick | drive: the car goes the way you push |
| arrows | directional pad | menus |
| return | Start | title screen |
| space | A | select |
| X | B | back |
| C, V | X, Y | |
| Q, E | shoulders | |
| left shift, left control | right, left trigger | |
| tab | Back | |

Controllers should work too, but are untested.

Run the tests with `ctest --test-dir build`.

## Layout

- `host/`: the runtime: kernel, file system, GPU command parser, shader
  translator, Metal renderer, input
- `tools/`: code generation and the progress page
- `patches/`, `config/`: changes to and settings for XenonRecomp
- `docs/`: designs, plans and the investigation log
