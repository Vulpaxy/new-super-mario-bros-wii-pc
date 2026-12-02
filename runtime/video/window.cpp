#include "window.h"

#include "input.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace video {
namespace {

std::vector<uint32_t> g_rgb;  // converted frame, 0x00RRGGBB
int g_width = 0, g_height = 0;
std::atomic<bool> g_closed{false};

uint8_t clamp8(int v) { return uint8_t(v < 0 ? 0 : v > 255 ? 255 : v); }

// ITU-R BT.601, the conversion the Wii's video encoder undoes.
uint32_t yuv_to_rgb(int y, int cb, int cr) {
    int c = y - 16, d = cb - 128, e = cr - 128;
    return uint32_t(clamp8((298 * c + 409 * e + 128) >> 8)) << 16 |
           uint32_t(clamp8((298 * c - 100 * d - 208 * e + 128) >> 8)) << 8 | clamp8((298 * c + 516 * d + 128) >> 8);
}

void convert(const uint8_t* xfb, int width, int height, int stride) {
    g_rgb.assign(size_t(width) * size_t(height), 0);
    for (int y = 0; y < height; ++y) {
        const uint8_t* row = xfb + size_t(y) * size_t(stride);
        uint32_t* out = g_rgb.data() + size_t(y) * size_t(width);
        for (int x = 0; x + 1 < width; x += 2, row += 4) {
            out[x] = yuv_to_rgb(row[0], row[1], row[3]);
            out[x + 1] = yuv_to_rgb(row[2], row[1], row[3]);
        }
    }
    g_width = width, g_height = height;
    // NSMBW_DUMP_FRAMES=<folder>: save every 120th frame (or NSMBW_DUMP_EVERY) as a picture, for
    // checking the renderer without watching the window. Pictures stay on this PC.
    static const char* dump = std::getenv("NSMBW_DUMP_FRAMES");
    static unsigned count = 0;
    static const unsigned every = std::getenv("NSMBW_DUMP_EVERY") ? std::max(1, std::atoi(std::getenv("NSMBW_DUMP_EVERY"))) : 120;
    if (dump && count++ % every == 0) {
        char name[64];
        std::snprintf(name, sizeof name, "/frame_%05u.bmp", count / every);
        save_bmp((std::string(dump) + name).c_str());
    }
}

}  // namespace

bool save_bmp(const char* path) {
    if (g_rgb.empty()) return false;
    std::FILE* f = std::fopen(path, "wb");
    if (!f) return false;
    const uint32_t row = uint32_t(g_width) * 3 + 3 & ~3u, size = 54 + row * uint32_t(g_height);
    uint8_t h[54] = {'B', 'M'};
    auto put32 = [&](int at, uint32_t v) { for (int i = 0; i < 4; ++i) h[at + i] = uint8_t(v >> (8 * i)); };
    put32(2, size), put32(10, 54), put32(14, 40), put32(18, uint32_t(g_width)), put32(22, uint32_t(g_height));
    h[26] = 1, h[28] = 24;
    put32(34, row * uint32_t(g_height));
    std::fwrite(h, 1, sizeof h, f);
    std::vector<uint8_t> line(row, 0);
    for (int y = g_height - 1; y >= 0; --y) {  // bottom-up
        for (int x = 0; x < g_width; ++x) {
            uint32_t c = g_rgb[size_t(y) * size_t(g_width) + size_t(x)];
            line[3 * size_t(x)] = uint8_t(c), line[3 * size_t(x) + 1] = uint8_t(c >> 8), line[3 * size_t(x) + 2] = uint8_t(c >> 16);
        }
        std::fwrite(line.data(), 1, line.size(), f);
    }
    std::fclose(f);
    return true;
}

const uint32_t* last_frame(int& width, int& height) {
    width = g_width, height = g_height;
    return g_rgb.empty() ? nullptr : g_rgb.data();
}
bool closed_by_user() { return g_closed; }

}  // namespace video

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace video {
namespace {

HWND g_hwnd = nullptr;

bool g_fullscreen = false;
WINDOWPLACEMENT g_placement{sizeof(WINDOWPLACEMENT)};

// Borderless over the whole monitor, or back to the window it was.
void toggle_fullscreen(HWND h) {
    const LONG_PTR style = GetWindowLongPtrA(h, GWL_STYLE);
    if (!g_fullscreen) {
        MONITORINFO mi{sizeof mi};
        if (!GetWindowPlacement(h, &g_placement) || !GetMonitorInfoA(MonitorFromWindow(h, MONITOR_DEFAULTTOPRIMARY), &mi)) return;
        SetWindowLongPtrA(h, GWL_STYLE, (style & ~WS_OVERLAPPEDWINDOW) | WS_POPUP);
        SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        g_fullscreen = true;
    } else {
        SetWindowLongPtrA(h, GWL_STYLE, (style & ~WS_POPUP) | WS_OVERLAPPEDWINDOW);
        SetWindowPlacement(h, &g_placement);
        SetWindowPos(h, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        g_fullscreen = false;
    }
    InvalidateRect(h, nullptr, TRUE);
}

LRESULT CALLBACK window_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CLOSE:
    case WM_DESTROY:
        g_closed = true;
        return 0;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        if (wp == VK_F11 || (msg == WM_SYSKEYDOWN && wp == VK_RETURN)) {  // F11 or Alt+Enter: full screen
            if (!(lp & 0x40000000)) toggle_fullscreen(h);
            return 0;
        }
        if (wp == VK_ESCAPE && g_fullscreen) {
            toggle_fullscreen(h);
            return 0;
        }
        if (wp == VK_ESCAPE) g_closed = true;
        input::key(int(wp), true);
        return 0;
    case WM_KEYUP:
    case WM_SYSKEYUP:
        input::key(int(wp), false);
        return 0;
    case WM_KILLFOCUS:
        input::release_all_keys();
        return 0;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        if (!g_rgb.empty()) {
            BITMAPINFO bi{};
            bi.bmiHeader.biSize = sizeof bi.bmiHeader;
            bi.bmiHeader.biWidth = g_width;
            bi.bmiHeader.biHeight = -g_height;  // top-down
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            RECT r;
            GetClientRect(h, &r);
            // The picture at 4:3, centred, with black bars where the window is wider or taller.
            int w = r.right, ht = r.bottom;
            if (w * 3 > ht * 4) w = ht * 4 / 3;
            else ht = w * 3 / 4;
            const int x = (r.right - w) / 2, y = (r.bottom - ht) / 2;
            if (x > 0) PatBlt(dc, 0, 0, x, r.bottom, BLACKNESS), PatBlt(dc, x + w, 0, r.right - x - w, r.bottom, BLACKNESS);
            if (y > 0) PatBlt(dc, 0, 0, r.right, y, BLACKNESS), PatBlt(dc, 0, y + ht, r.right, r.bottom - y - ht, BLACKNESS);
            SetStretchBltMode(dc, HALFTONE);
            SetBrushOrgEx(dc, 0, 0, nullptr);
            StretchDIBits(dc, x, y, w, ht, 0, 0, g_width, g_height, g_rgb.data(), &bi, DIB_RGB_COLORS, SRCCOPY);
        }
        EndPaint(h, &ps);
        return 0;
    }
    default: return DefWindowProc(h, msg, wp, lp);
    }
}

}  // namespace

// NSMBW_WINDOW: the window's size, "1" (640x480), "2", "3", or "fullscreen".
bool open(const char* title, int width, int height) {
    SetProcessDPIAware();
    const char* size = std::getenv("NSMBW_WINDOW");
    const bool full = size && std::string(size) == "fullscreen";
    const int scale = size && std::atoi(size) >= 1 && std::atoi(size) <= 4 ? std::atoi(size) : 1;
    width = 640 * scale, height = 480 * scale;  // 4:3, as a TV shows the picture
    WNDCLASSA wc{};
    wc.lpfnWndProc = window_proc;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = "nsmbw";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassA(&wc);
    RECT r{0, 0, width, height};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    g_hwnd = CreateWindowA("nsmbw", title, WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left,
                           r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
    if (!g_hwnd) return false;
    ShowWindow(g_hwnd, SW_SHOW);
    if (full) toggle_fullscreen(g_hwnd);
    return true;
}

void close() {
    if (g_hwnd) DestroyWindow(g_hwnd), g_hwnd = nullptr;
}

void present(const uint8_t* xfb, int width, int height, int stride) {
    if (width <= 0 || height <= 0) return;
    convert(xfb, width, height, stride);  // also without a window (--no-window, tests)
    if (!g_hwnd) return;
    InvalidateRect(g_hwnd, nullptr, FALSE);
    UpdateWindow(g_hwnd);
}

bool pump() {
    MSG m;
    while (PeekMessageA(&m, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&m);
        DispatchMessageA(&m);
    }
    return !g_closed;
}

}  // namespace video

#else  // no window support: the runtime still works headless

namespace video {
bool open(const char*, int, int) { return false; }
void close() {}
void present(const uint8_t* xfb, int width, int height, int stride) {
    if (width > 0 && height > 0) convert(xfb, width, height, stride);
}
bool pump() { return true; }
}  // namespace video

#endif
