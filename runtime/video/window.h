// The game's window: shows the external frame buffer (XFB) the game presents.
//
// The XFB is 16-bit-per-pixel YUV 4:2:2 in guest memory: two pixels per 4 bytes
// (Y0 Cb Y1 Cr). This converts it to RGB and puts it on screen. On platforms with
// no window support it does nothing, so the runtime still builds and runs headless.
#pragma once
#include <cstdint>

namespace video {

// Opens the window. Returns false if there is no window support, in which case
// present() and pump() are harmless no-ops.
bool open(const char* title, int width, int height);
void close();

// Converts and shows one frame. `xfb` points at `height` rows of `stride` bytes.
void present(const uint8_t* xfb, int width, int height, int stride);
// Handles window messages. Returns false once the user has closed the window.
bool pump();
bool closed_by_user();
// The last converted frame, as 0x00RRGGBB pixels (for tests and screenshots).
const uint32_t* last_frame(int& width, int& height);
// Writes the last converted frame as a 24-bit BMP.
bool save_bmp(const char* path);

}  // namespace video
