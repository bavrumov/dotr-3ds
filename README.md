# dotr-3ds

An aspirational native Old 3DS port of Yu-Gi-Oh! The Duelists of the Roses (PS2, USA), built on the
byte-matching decompilation at https://gitlab.com/Zusk/dotr-decompilation. It targets the full game
(3D board, models, attack animations, cutscenes) with the 3DS stereoscopic 3D slider off.

This repo has no game code or data of its own. The decomp is used unmodified from
`../dotr-decompilation`. You need your own disc image.

Knowledge base: `(maintainer's notes, not in the repo)`.

## Layout
| Path | Contents |
|---|---|
| `docker/Dockerfile.decomp` | Native arm64 Linux env that runs the decomp's PS2 toolchain on Apple Silicon |
| `tools/pyshim/sitecustomize.py` | Redirects the decomp's pinned x86-64 tool launches to arm64-runnable equivalents |
| `host-shim/map32.h` | Emulates x86 `MAP_32BIT` so the decomp's host tests build on arm64 |

## Build the decomp (byte-matching check)
```sh
docker build --load -t dotr-decomp -f docker/Dockerfile.decomp docker
cd ..
D="docker run --rm -v $PWD/dotr-decompilation:/work -v $PWD/../dotr-3ds/tools/pyshim:/pyshim:ro -e PYTHONPATH=/pyshim dotr-decomp"
$D make tools          # once; downloads pinned tools into the decomp's .tooling/
$D env DOTR_ISO=... make prepare   # or put the ISO in dotr-decompilation/baserom/
$D make rebuild        # expect "identical": true
```

## Host build of the C (arm64)
```sh
docker run --rm -v $PWD/dotr-decompilation:/work -v $PWD/../dotr-3ds/host-shim:/shim:ro dotr-decomp bash -c \
  'cmake -S . -B build/host-arm64 -DCMAKE_C_FLAGS="-D_GNU_SOURCE -include /shim/map32.h -fno-pie" -DCMAKE_EXE_LINKER_FLAGS=-no-pie \
   && cmake --build build/host-arm64 -j10 && ctest --test-dir build/host-arm64 -j10 --timeout 60'
```

## Headless macOS build (AI vs AI duel, no graphics)
`dotr-headless` compiles every decomp source (read in place) plus `platform/` into one native
arm64 executable and plays a duel with both sides on the AI. It loads the game's ELF from the
decomp's `out/` and reads files from the ISO at run time. Nothing from the disc is compiled in.

Prerequisites: Xcode command-line tools, `brew install cmake llvm lld wabt wasi-libc wasi-runtimes`,
and the decomp with `make prepare` done (see above), so that `out/ntsc-u/SLUS_205.15` exists.

```sh
cmake -S . -B build && cmake --build build -j && ./build/dotr-headless
```

The default paths are `../dotr-decompilation` and the ISO directory next
to it. Override them with `-DDOTR_DECOMP=... -DDOTR_ISO_DIR=...` or at run time with `--elf`/`--iso`.
`./build/dotr-headless -h` lists the options (decks, AI controllers, seed, frame limit, `-v` levels).
It prints each turn's phase changes and LP, then the winner and final LP. It also lists every
library stub and overlay call it made. The exit code is 0 when a duel ends.

Pipeline: decomp C to wasm32 bitcode (`tools/wasmcc.py`, which widens `long` to the EE's 64 bits),
then `tools/bind_symbols.py` binds symbols to their PS2 addresses, then wasm-ld, then wasm2c
(`tools/patch_wasm2c.py`), then host clang. wasm linear memory addresses are PS2 addresses, because
macOS arm64 cannot map memory below 4 GiB. The host backs only the regions the game uses (about
42 MB) behind a 16 MB segment table (`platform/host/segmem.c`), the same layout the 3DS uses.
`-DDOTR_SEG_CHECK=OFF` drops the per-access region check (on by default on macOS). See the KB.

## Headless 3DS build (same duel, log on the top screen)
Needs devkitPro (the macOS `devkitpro-pacman` installer, then `sudo dkp-pacman -S 3ds-dev`) and the
macOS build above, which generates the C in `build/w2c`.

```sh
make -C platform/3ds -j        # -> platform/3ds/dotr-headless.3dsx
```

Copy `dotr-headless.3dsx` to `sdmc:/3ds/`, and the decomp's `out/ntsc-u/SLUS_205.15` and the `.iso`
to `sdmc:/3ds/dotr/` (never committed). Launch it from the Homebrew Launcher. The log also goes to
`sdmc:/3ds/dotr/dotr-headless.log`. `DOTR_SEG_CHECK=1`
builds with the region check.
