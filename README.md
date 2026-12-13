# dotr-3ds

A native **Old 3DS** port of *Yu-Gi-Oh! The Duelists of the Roses* (PS2, USA, SLUS-20515), built
on the byte-matching decompilation at https://gitlab.com/Zusk/dotr-decompilation.

**Status: beta.** The campaign is playable from the title screen. That includes the story scenes,
the world map, deck building, 3D duels with the full board, models and music and sound effects,
and saving to the memory card. It is slow: duels run at about half the PS2's speed (see
[Performance](#performance)) and show about one frame in seven.

This repo contains **no game code or data**. You need your own copy of the game (a disc image you
made from your own disc) and a checkout of the decomp, which reads its game code out of that image.

## Known issues

- **Equipping a spell from your hand can freeze a duel.** The board keeps animating, but the
  duel does not advance. Quit with L+R+START (the save on the memory card is not affected).
- **No monster attack animations and no card-effect animations.** They live in about 760 compiled
  MIPS modules on the disc that the port does not run yet. The duel's results are applied without
  them. This is also the cause of the freeze above.
- **No monster sound effects** (their banks sit inside `SOUND/MONSTER/SEGRP.MRG`, not mapped yet).
  Music, menu and card sounds play.
- **Slow:** duels are 40–66 ms per game step (15–25 steps a second, about 3 shown frames a
  second). The campaign map is about 41 ms.
- **No movies** (the opening and the endings are skipped).
- Tested on **one Old 3DS** only. A New 3DS should work and be faster, but has not been tried.

## Running it on a 3DS

You need a 3DS with custom firmware and the Homebrew Launcher, and the DSP firmware dump
(`/3ds/dspfirm.cdc`, made by the *DSP1* homebrew) for sound. Put these on the SD card:

| SD card path | What |
|---|---|
| `/3ds/dotr-headless.3dsx` | the port (built below) |
| `/3ds/dotr/SLUS_205.15` | the game's executable, which the decomp's `make prepare` extracts to `out/ntsc-u/` |
| `/3ds/dotr/*.iso` | your disc image |

Launch **DotR 3DS** from the Homebrew Launcher. Saves go to `/3ds/dotr/mc0/` (a PS2 memory card
folder) and a log to `/3ds/dotr/dotr-headless.log`.

Controls are listed in [docs/controls.md](docs/controls.md) and on the bottom screen: A/B/X/Y are
cross, circle, triangle and square, and **L+R+START quits**. The bottom screen's top row shows
the speed (frames shown a second, ms a step, game steps a second).

## Building

The build runs on macOS (Apple Silicon). It compiles the decomp's C, read in place from its
checkout, together with this repo's platform layer.

1. **The decomp.** Clone https://gitlab.com/Zusk/dotr-decompilation next to this repo (as
   `../dotr-decompilation`) and run its `make prepare` with your disc image, so that
   `out/ntsc-u/SLUS_205.15` exists. On Apple Silicon the decomp's toolchain runs in this repo's
   Docker image (see [Checking the decomp](#checking-the-decomp)).
2. **macOS build** (also generates the C the 3DS build compiles). Install the Xcode command-line
   tools and `brew install cmake llvm lld wabt wasi-libc wasi-runtimes`, then:
   ```sh
   cmake -S . -B build && cmake --build build -j
   ```
   The decomp and disc locations default to `../dotr-decompilation` and `../disc`. Set
   `-DDOTR_DECOMP=... -DDOTR_ISO_DIR=...`, or put them in an untracked `local.cmake`.
3. **3DS build.** Install devkitPro (`sudo dkp-pacman -S 3ds-dev`), then:
   ```sh
   make -C platform/3ds -j        # -> platform/3ds/dotr-headless.3dsx
   ```
   `tools/upload3ds.sh` copies it to the 3DS through *ftpd* and checks it. Pass the address as
   `DOTR_FTP=host:port`, or write it to an untracked `tools/.ftp`.

### On the Mac

`./build/dotr-headless --boot` plays the game headless. Useful options: `--input "F:MASK[/HOLD],..."`
scripts the pad, `--dump DIR --dump-frames ...` writes frames (`--gpu-sim` renders them through
the same 3D path the 3DS uses), `--mc DIR` uses a memory card folder, and `DOTR_SND_WAV=file.wav`
records the sound. Without `--boot` it plays an AI-vs-AI duel and exits 0 when the duel ends.
`-h` lists the rest.

### Checking the decomp

The decomp is used **unmodified**: its `make rebuild` must stay byte-identical. On Apple Silicon:

```sh
docker build --load -t dotr-decomp -f docker/Dockerfile.decomp docker
cd ../dotr-decompilation
D="docker run --rm -v $PWD:/work -v $PWD/../dotr-3ds/tools/pyshim:/pyshim:ro -e PYTHONPATH=/pyshim dotr-decomp"
$D make tools      # once
$D make prepare    # with the ISO in baserom/
$D make rebuild    # expect "identical": true
```

## How it works

```
decomp C (unmodified) + platform/wasm  --clang-->  wasm32  --wasm2c-->  C  --clang / devkitARM-->  native
                                                                          + platform/host (GS, VU1, GPU, sound, disc, memory card)
```

- **The game.** The decomp's C, compiled unmodified to wasm32 (`tools/wasmcc.py`; `long` is
  widened to the EE's 64 bits), linked with each symbol bound to its PS2 address
  (`tools/bind_symbols.py`), then turned back into C with wasm2c. The wasm memory's addresses
  *are* the PS2's, so the game's pointers work as they are. The host backs only the 42 MB the game
  uses, through a segment table (`platform/host/segmem.c`).
- **The PS2 libraries** (`platform/wasm/`): disc reads from the ISO, memory card on host files,
  the pad, threads and IOP calls, and the 13 VU0 routines written in C.
- **Overrides** (`platform/overrides.txt`): about 20 game functions are replaced. Most include
  the decomp's own source with small changes:
  - `Main_Draw`: skips parts of undrawn frames;
  - the camera: no NaN when looking straight down;
  - a destroy-effect wait that the missing overlays never end;
  - the sound gate (`SzSound_*`).
- **Graphics** (`platform/host/`):
  - `gs.c` replays the game's PS2 graphics stream: DMA chains, VIF, GIF, textures, CLUTs.
  - `vu1_hle.c` reads the game's two VU1 microprograms' batches directly (rigid and skinned
    models) instead of emulating VU1.
  - `gs_hw.c` turns everything into GPU draws, with a texture cache and render-to-texture.
  - `gs_c3d.c` draws with citro3D, using PICA200 shaders in `platform/3ds/shaders/`.
  - `gs_sim.c` is a software version of the same GPU path, used on the Mac for checks.
- **Sound** (`platform/host/sound.c`):
  - **Music:** streams the original 48 kHz PCM music from the disc image, looping as
    `PCMLIST.BIN` says.
  - **Effects:** the system and card banks are decoded from PS-ADPCM and pitched with the
    original driver's own note table. They play on the 3DS DSP (ndsp).
- **Two cores:** the game runs on core 1 and the graphics on core 0, joined by a render queue.
  The host shows one frame in seven, and on the others the game skips building 3D models and
  parts of the board.

## Performance

Old 3DS, 268 MHz ARM11, from the on-console log:

| Scene | ms a step | Game steps / s | Bound by |
|---|---|---|---|
| Duel, early | 37–44 | 23–27 | graphics core |
| Duel, busy board | 48–66 | 15–21 | graphics core |
| Campaign map | ~41 | ~24 | graphics core |
| Game logic alone | 9–15 | | |

The graphics core's time goes to many parts, the largest each 8–13%: model batches
(about 2,800 tiny batches a drawn frame), skinning animated monsters (~700 cycles a bone on the
ARM11's FPU), unpacking model data, reading the GS stream and texture uploads. The history of
what was tried, what was kept and what each change gained is in the commit log.

## Layout

| Path | Contents |
|---|---|
| `platform/wasm/` | PS2 libraries, the frame driver and overrides, compiled with the game |
| `platform/host/` | native host: GS/VIF/VU1, GPU backends, sound, disc, memory card, profiler |
| `platform/3ds/` | devkitARM Makefile, PICA200 shaders, icon |
| `tools/` | the wasm pipeline, debugging tools (GS dumps, VU disassembler), the upload script |
| `docker/` | native arm64 image that runs the decomp's PS2 toolchain |
| `host-shim/` | `MAP_32BIT` emulation for the decomp's own host tests on arm64 |
| `docs/controls.md` | controls |

## License

The code in this repo is under the [MIT License](LICENSE). The decomp it builds on is CC0.

## Legal

*Yu-Gi-Oh! The Duelists of the Roses* is © Konami and Kazuki Takahashi. This project is not
affiliated with them. It ships no game code, data or assets: you need your own game.
