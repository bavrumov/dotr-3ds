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
