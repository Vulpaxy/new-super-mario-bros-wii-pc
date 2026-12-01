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

## Status

Planning. First milestone: boot to the title screen with keyboard input on Windows.
