# Controls (3DS build)

Also shown on the 3DS bottom screen. The mapping lives in `pad_from_3ds` in `platform/host/main.c`.

| 3DS | PS2 | Notes |
|---|---|---|
| A | Cross | Confirm (the USA build confirms with cross) |
| B | Circle | |
| X | Triangle | |
| Y | Square | |
| L / R | L1 / R1 | |
| ZL / ZR | L2 / R2 | New 3DS only |
| D-pad or Circle Pad | D-pad | |
| START | START | |
| SELECT | SELECT | |
| L + R + START | — | Quit |
| SELECT + R | — | Fast-forward while held |
| SELECT + L | — | Speed test: cycle 3D models (all drawn → board and monsters hidden → all 3D hidden); logged as `models:` |
| SELECT + X | — | Speed test: toggle leaving the board out of undrawn frames (on by default); logged as `undrawn frames:` |
| Tap the touch screen | — | Screenshot to `/3ds/dotr/` |
| Hold L at launch | — | Run the AI-vs-AI test duel instead of the game |
| Hold Y at launch | — | One core (game and graphics both on core 0), for comparison; the default runs the game on core 1 and graphics on core 0 |

The bottom screen's top row shows the speed, updated once a second: frames shown per second, mean ms per frame, and game frames per second.

On macOS, `dotr-headless --boot --input "F:MASK[/HOLD],..."` scripts pad 0. MASK is hex, active
high: 0x0800 START, 0x0100 SELECT, 0x1000 up, 0x2000 right, 0x4000 down, 0x8000 left, 0x0040 cross,
0x0020 circle, 0x0010 triangle, 0x0080 square, 0x0004 L1, 0x0008 R1, 0x0001 L2, 0x0002 R2.
