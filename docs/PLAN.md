# Plan

## Milestones
1. Disc reader: open the user's image, identify region/version by hash, extract main.dol and RELs.
2. Recompiler: PowerPC (Broadway) to C++, using the community NSMBW decompilation's symbol map for function names.
3. Runtime bring-up: memory map, OS/thread stubs, file system, boot to first frame.
4. GX renderer: enough to draw the title screen.
5. Input: sideways-Wiimote emulation + launcher control mapping.
6. Audio, saves, polish, Windows release of the tool only.

## Rules
- No game code, assets or generated output in the repo or in releases.
- Everything game-derived lives in `build/` on the user's machine.

## Prior art to study
- NSMBW decompilation: https://nsmbw-community.github.io/NSMBW-Decomp/docs/index.html
- DolRecomp (Wii/GameCube static recompiler)
- gcrecomp
- Mario Kart Wii static recompilation (first public Wii recomp)
