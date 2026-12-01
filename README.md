# nsmbw-recomp

A downloadable tool that turns **your own legally obtained copy** of New Super Mario Bros. Wii into a native PC build, with a launcher for mapping keyboard and gamepad controls (no Wiimote needed).

**This repository contains no game code or assets, and never will.** You point the launcher at your own disc image; extraction, recompilation and the build all happen on your machine. Generated code is derived from the game and must not be redistributed.

## How it works

1. **Extract** (`tools/extract`): reads your disc image, verifies it by checksum, and unpacks the executable and data into a local, git-ignored `build/` folder.
2. **Recompile** (`recompiler/`): translates the game's PowerPC code into C++ ahead of time.
3. **Runtime** (`runtime/`): stands in for the Wii hardware.
   - `gx/` graphics (GX to Vulkan/OpenGL)
   - `audio/` sound
   - `input/` emulates a sideways Wiimote from keyboard/gamepad (shake = a button)
   - `fs/` file loading and saves
4. **Launcher** (`launcher/`): choose your disc image, run the build, map controls, pick resolution.

## Extracting your disc

```
cmake -S . -B build && cmake --build build --config Release
nsmbw-extract "path\to\your\game.wbfs" build\game
```

Your own Dolphin install does the decrypting (`DolphinTool extract`), so this project never handles the Wii disc key, and every format Dolphin reads works (ISO, WBFS, RVZ, ...). Dolphin is found in the standard locations or any `dolphin*` folder in Downloads; pass `--dolphin <folder>` otherwise. Without Dolphin, a built-in ISO/WBFS reader can use a `keys.bin` dumped from your own console.

## Recompiling

```
nsmbw-recomp build\game\sys\main.dol build\recomp --hle runtime\hle\smne01_rev2.txt --rels build\game\files\rels [--symbols symbols.txt]
```

Writes C++ for every function it finds (entry point, `bl` targets and any addresses in the optional symbol file) plus `coverage.txt`, which lists the instructions not translated yet. Paired-single math (`ps_*`, `psq_*`) is the next big piece.

## Building and booting

```
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DNSMBW_GENERATED_DIR=<nsmbw-recomp output>
cmake --build build --target nsmbw
build\runtime\nsmbw.exe <extracted game folder>
```

`nsmbw` loads `main.dol` into emulated memory, sets up the values the Wii's boot code leaves in low memory, and runs the recompiled entry point. For now it logs where execution stops (an unknown indirect call, an untranslated instruction, or hardware it doesn't emulate yet) so the runtime can be filled in piece by piece.

What the runtime provides so far:

- **IOS stand-in.** The game's requests to the Wii's I/O processor are answered on the PC. Disc reads (`/dev/di`) are served from the extracted files, using the disc's own file table to find which file each offset came from. The console's internal storage is a `nand` folder next to the extracted game (or `--nand <folder>`); default system settings (`SYSCONF`, `setting.txt`) are created there on first run, and save data will go there too.
- **Interrupts.** Recompiled code checks for pending interrupts at loop back-edges and when it re-enables interrupts, then runs the game's own handler. IPC replies, the 60 Hz video interrupt, DSP/ARAM interrupts and the decrementer are delivered.
- **REL modules.** Most of the game's code lives in compressed modules under `files/rels`. `--rels` makes the recompiler decompress them, link them at fixed addresses at the top of MEM2 and translate them with `main.dol`; when the game links a module at run time, the runtime puts the same linked image at that address.
- **A window.** The frame buffer the game copies its rendered image to is converted from YUV to RGB and shown each screen refresh. `--no-window` runs without a window.
- **Drawing on the graphics chip** (`runtime/gx/gl_renderer.cpp`, OpenGL 3.3, loaded at run time: WGL on Windows, EGL elsewhere). Vertices are still transformed on the CPU; the colour combiner, textures, indirect lookups, alpha test, fog, depth and blending run per pixel in a shader. Copies out of the EFB read the pixels back, so frame buffers and copied textures land in guest memory as on hardware. It falls back to the CPU renderer below when OpenGL isn't there; `NSMBW_RENDERER=cpu` forces that. `gx_diff_test` draws random scenes both ways and compares them.
- **A software renderer** (`runtime/gx/gpu.cpp`). Draw commands are transformed (matrices, projection, lighting, texture-coordinate generation), clipped and rasterised into a 640x528 frame buffer with depth. Pixels go through the game's texture lookups (all GX texture formats, palettes), colour combiner (TEV), alpha test, depth test and blending. Copies out of it write the YUV frame buffer the window shows, or textures in the game's own formats. It runs on its own thread beside the game and fills pixels on all cores. Indirect textures and fog are drawn. Not done yet: mipmaps.
  - `NSMBW_DUMP_FRAMES=<folder>` saves every 120th frame as a BMP there (the pictures stay on your PC).
  - `NSMBW_CULL=flip` or `off` changes which triangle faces are hidden, in case shapes are missing.
  - Picture quality drops automatically while drawing can't keep up (every other pixel in each direction: about four times less work, a blockier picture) and comes back when it can. `NSMBW_QUALITY=high` or `low` fixes it either way.
  - The picture is drawn 30 times a second (every other frame, each shown twice) while the game itself runs at full speed. `NSMBW_FPS=60` draws every frame.
- **Controls.** Keyboard and gamepads (XInput) stand in for a Wii Remote held sideways. The game's KPAD/WPAD calls are replaced so it sees one remote on channel 0. The mapping is read from `controls.ini` next to the game folder (written with the defaults on first run; `--controls <file>` for another). Defaults:

  | Action | Keyboard | Gamepad |
  |---|---|---|
  | Move | Arrow keys | D-pad, left stick |
  | Jump (2) | Space, Z | A |
  | Run / fire (1) | X, Shift | X, B |
  | Shake (spin) | Ctrl, S | Y, RT |
  | A (menus, "press A") | Enter | RB |
  | B | C | LB |
  | Pause (+) | P | Start |
  | − | M | Back |
  | Home | H | |
  - The window is 640x480; `NSMBW_WINDOW=2`, `3` or `fullscreen` makes it bigger. F11 or Alt+Enter switches to full screen.
- **Launcher** (`nsmbw-launcher.exe`, built next to `nsmbw.exe`). Finds the extracted game folder near it (or Browse...), maps each action by clicking it and pressing a key or controller button, and offers frame rate (30/60), drawing resolution (auto/full/half), window size, and drawing on the graphics chip or the CPU. Play saves the controls to `controls.ini` and starts the game; the other choices are kept in `launcher.ini`.
- **Threads.** Each game thread runs on its own host fiber. The SDK's `OSSaveContext`/`OSLoadContext` are found automatically by the recompiler and replaced.

## Status

Disc extractor works (verified on a real USA Rev 2 disc via DolphinTool). First milestone: boot to the title screen with keyboard input on Windows.
