// The launcher: choose the game folder, map controls by pressing keys or gamepad
// buttons, pick frame rate, drawing resolution and window size, then start the game.
//
// Controls are saved where the game reads them (controls.ini next to the game
// folder); the other settings go in launcher.ini next to this program and reach
// the game as environment variables.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shlobj.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "input.h"

namespace fs = std::filesystem;

namespace {

const char* const kActionText[input::kActionCount] = {
    "Move left", "Move right", "Look up / climb", "Crouch / ground pound", "Jump (remote 2)", "Run / fireball (remote 1)",
    "A (menus)", "B (menus)", "Pause (+)", "Minus (-)", "Home menu", "Shake (spin jump)"};

enum : int {
    kIdBrowse = 100,
    kIdKey = 200,   // + action
    kIdPad = 300,   // + action
    kIdFps = 400,
    kIdQuality,
    kIdWindow,
    kIdRenderer,
    kIdReset,
    kIdSave,
    kIdPlay,
    kIdFolder,
    kIdHint,
    kTimerPad = 1,
};

HWND g_main, g_folder, g_hint, g_key[input::kActionCount], g_pad[input::kActionCount], g_fps, g_quality, g_window, g_renderer;
HFONT g_font;
double g_scale = 1;
fs::path g_exe_dir, g_game;
int g_capture = -1;      // the action waiting for a key or button
bool g_capture_pad = false;
uint32_t g_pad_held = 0;  // gamepad buttons already down when capture started

int S(int v) { return int(v * g_scale + 0.5); }

bool is_game_folder(const fs::path& p) {
    std::error_code ec;
    return fs::exists(p / "sys" / "main.dol", ec) || fs::exists(p / "DATA" / "sys" / "main.dol", ec);
}

// Looks for the extracted game near this program: in each folder from here up,
// and in the folders directly inside it.
fs::path find_game() {
    std::error_code ec;
    fs::path dir = g_exe_dir;
    for (int up = 0; up < 6 && !dir.empty(); ++up) {
        if (is_game_folder(dir)) return dir;
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
            if (it->is_directory(ec) && is_game_folder(it->path())) return it->path();
        if (dir == dir.parent_path()) break;
        dir = dir.parent_path();
    }
    return {};
}

fs::path controls_path() { return g_game.empty() ? fs::path() : g_game.parent_path() / "controls.ini"; }

std::string read_setting(const std::string& key, const std::string& fallback) {
    std::ifstream f(g_exe_dir / "launcher.ini");
    for (std::string line; std::getline(f, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind(key + "=", 0) == 0) return line.substr(key.size() + 1);
    }
    return fallback;
}

const char* const kFps[] = {"30", "60"};
const char* const kQuality[] = {"auto", "high", "low"};
const char* const kWindow[] = {"1", "2", "3", "fullscreen"};
const char* const kRenderer[] = {"gl", "cpu"};

int index_of(const char* const* list, int n, const std::string& v, int fallback) {
    for (int i = 0; i < n; ++i)
        if (v == list[i]) return i;
    return fallback;
}

int combo(HWND c) { return int(SendMessageA(c, CB_GETCURSEL, 0, 0)); }

void show_bindings() {
    for (int a = 0; a < input::kActionCount; ++a)
        for (int pad = 0; pad < 2; ++pad) {
            std::string text;
            if (g_capture == a && g_capture_pad == bool(pad)) {
                text = pad ? "Press a button..." : "Press a key...";
            } else {
                for (int code : input::bindings(pad != 0, a)) text += (text.empty() ? "" : ", ") + input::code_name(pad != 0, code);
                if (text.empty()) text = "(none)";
            }
            SetWindowTextA(pad ? g_pad[a] : g_key[a], text.c_str());
        }
}

void load_controls() {
    input::reset_defaults();
    const fs::path p = controls_path();
    std::error_code ec;
    if (!p.empty() && fs::exists(p, ec)) input::load(p.string());
}

void show_folder() {
    SetWindowTextA(g_folder, g_game.empty() ? "(not found: choose the extracted game folder)" : g_game.string().c_str());
}

bool save() {
    std::ofstream s(g_exe_dir / "launcher.ini");
    s << "game=" << g_game.string() << "\n"
      << "fps=" << kFps[combo(g_fps)] << "\n"
      << "quality=" << kQuality[combo(g_quality)] << "\n"
      << "window=" << kWindow[combo(g_window)] << "\n"
      << "renderer=" << kRenderer[combo(g_renderer)] << "\n";
    if (g_game.empty()) return false;
    std::ofstream c(controls_path());
    c << input::to_text();
    return bool(c);
}

void stop_capture() {
    if (g_capture_pad) KillTimer(g_main, kTimerPad);
    g_capture = -1;
    g_capture_pad = false;
    show_bindings();
}

void start_capture(int action, bool pad) {
    if (g_capture >= 0) stop_capture();
    g_capture = action;
    g_capture_pad = pad;
    if (pad) {
        g_pad_held = input::pad_buttons();
        SetTimer(g_main, kTimerPad, 30, nullptr);
    }
    SetFocus(g_main);  // key presses come to the window, not the button
    show_bindings();
}

void browse() {
    BROWSEINFOA bi{};
    bi.hwndOwner = g_main;
    bi.lpszTitle = "Choose the folder with the extracted game (it contains sys\\main.dol or DATA\\sys\\main.dol)";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE id = SHBrowseForFolderA(&bi);
    if (!id) return;
    char path[MAX_PATH] = {};
    const bool ok = SHGetPathFromIDListA(id, path);
    CoTaskMemFree(id);
    if (!ok) return;
    if (!is_game_folder(path)) {
        MessageBoxA(g_main, "That folder doesn't contain the extracted game (sys\\main.dol).", "Game folder", MB_ICONWARNING);
        return;
    }
    g_game = path;
    show_folder();
    load_controls();
    show_bindings();
}

void play() {
    if (g_game.empty() || !is_game_folder(g_game)) {
        MessageBoxA(g_main, "Choose the extracted game folder first.", "Play", MB_ICONWARNING);
        return;
    }
    const fs::path exe = g_exe_dir / "nsmbw.exe";
    std::error_code ec;
    if (!fs::exists(exe, ec)) {
        MessageBoxA(g_main, ("nsmbw.exe wasn't found next to the launcher:\n" + exe.string()).c_str(), "Play", MB_ICONERROR);
        return;
    }
    if (!save()) {
        MessageBoxA(g_main, ("Couldn't save the controls to\n" + controls_path().string()).c_str(), "Play", MB_ICONERROR);
        return;
    }
    SetEnvironmentVariableA("NSMBW_FPS", kFps[combo(g_fps)]);
    SetEnvironmentVariableA("NSMBW_QUALITY", kQuality[combo(g_quality)]);
    SetEnvironmentVariableA("NSMBW_WINDOW", kWindow[combo(g_window)]);
    SetEnvironmentVariableA("NSMBW_RENDERER", kRenderer[combo(g_renderer)]);
    std::string cmd = "\"" + exe.string() + "\" \"" + g_game.string() + "\" --controls \"" + controls_path().string() + "\"";
    STARTUPINFOA si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessA(exe.string().c_str(), &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, g_exe_dir.string().c_str(), &si, &pi)) {
        MessageBoxA(g_main, "Couldn't start nsmbw.exe.", "Play", MB_ICONERROR);
        return;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    DestroyWindow(g_main);
}

HWND make(const char* cls, const char* text, DWORD style, int x, int y, int w, int h, int id) {
    HWND c = CreateWindowA(cls, text, WS_CHILD | WS_VISIBLE | style, S(x), S(y), S(w), S(h), g_main,
                           reinterpret_cast<HMENU>(static_cast<intptr_t>(id)), GetModuleHandleA(nullptr), nullptr);
    SendMessageA(c, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);
    return c;
}

HWND make_combo(int x, int y, int w, int id, std::initializer_list<const char*> items, int sel) {
    HWND c = make("COMBOBOX", "", CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, x, y, w, 200, id);
    for (const char* i : items) SendMessageA(c, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(i));
    SendMessageA(c, CB_SETCURSEL, WPARAM(sel), 0);
    return c;
}

void build() {
    make("STATIC", "Game folder:", 0, 12, 15, 80, 20, 0);
    g_folder = make("EDIT", "", ES_READONLY | ES_AUTOHSCROLL | WS_BORDER, 96, 12, 340, 22, kIdFolder);
    make("BUTTON", "Browse...", BS_PUSHBUTTON | WS_TABSTOP, 444, 11, 84, 24, kIdBrowse);
    make("STATIC", "Action", 0, 12, 50, 180, 20, 0);
    make("STATIC", "Keyboard", 0, 200, 50, 160, 20, 0);
    make("STATIC", "Controller", 0, 370, 50, 158, 20, 0);
    for (int a = 0; a < input::kActionCount; ++a) {
        const int y = 72 + a * 28;
        make("STATIC", kActionText[a], 0, 12, y + 4, 184, 20, 0);
        g_key[a] = make("BUTTON", "", BS_PUSHBUTTON | WS_TABSTOP, 200, y, 160, 25, kIdKey + a);
        g_pad[a] = make("BUTTON", "", BS_PUSHBUTTON | WS_TABSTOP, 370, y, 158, 25, kIdPad + a);
    }
    const int y = 72 + input::kActionCount * 28 + 4;
    g_hint = make("STATIC", "Click a box, then press a key or controller button. Esc cancels, Delete clears it.", 0, 12, y,
                  516, 20, kIdHint);
    make("STATIC", "Frame rate:", 0, 12, y + 34, 80, 20, 0);
    g_fps = make_combo(96, y + 30, 96, kIdFps, {"30 fps", "60 fps"}, index_of(kFps, 2, read_setting("fps", "30"), 0));
    make("STATIC", "Resolution:", 0, 204, y + 34, 76, 20, 0);
    g_quality = make_combo(282, y + 30, 92, kIdQuality, {"Auto", "Full", "Half"},
                           index_of(kQuality, 3, read_setting("quality", "auto"), 0));
    make("STATIC", "Window:", 0, 386, y + 34, 52, 20, 0);
    g_window = make_combo(440, y + 30, 88, kIdWindow, {"640x480", "1280x960", "1920x1440", "Full screen"},
                          index_of(kWindow, 4, read_setting("window", "1"), 0));
    make("STATIC", "Drawing:", 0, 12, y + 66, 80, 20, 0);
    g_renderer = make_combo(96, y + 62, 278, kIdRenderer, {"Graphics chip (fast)", "CPU (if the picture looks wrong)"},
                            index_of(kRenderer, 2, read_setting("renderer", "gl"), 0));
    make("STATIC", "Auto resolution (CPU drawing) goes to half resolution only while the game would lag. F11: full screen.",
         0, 12, y + 94, 516, 20, 0);
    make("BUTTON", "Reset controls", BS_PUSHBUTTON | WS_TABSTOP, 12, y + 124, 120, 30, kIdReset);
    make("BUTTON", "Save", BS_PUSHBUTTON | WS_TABSTOP, 316, y + 124, 100, 30, kIdSave);
    make("BUTTON", "Play", BS_DEFPUSHBUTTON | WS_TABSTOP, 428, y + 124, 100, 30, kIdPlay);
}

LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_COMMAND: {
        const int id = LOWORD(wp);
        if (id >= kIdKey && id < kIdKey + input::kActionCount) start_capture(id - kIdKey, false);
        else if (id >= kIdPad && id < kIdPad + input::kActionCount) start_capture(id - kIdPad, true);
        else if (id == kIdBrowse) browse();
        else if (id == kIdReset) input::reset_defaults(), show_bindings();
        else if (id == kIdSave) {
            if (save()) SetWindowTextA(g_hint, ("Saved to " + controls_path().string()).c_str());
            else MessageBoxA(h, "Choose the extracted game folder first: the controls are saved next to it.", "Save", MB_ICONWARNING);
        } else if (id == kIdPlay) play();
        return 0;
    }
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        if (g_capture >= 0) {
            const int a = g_capture;
            int code = int(wp);
            if (code == VK_LSHIFT || code == VK_RSHIFT) code = VK_SHIFT;
            if (code == VK_LCONTROL || code == VK_RCONTROL) code = VK_CONTROL;
            if (code == VK_ESCAPE) {
                stop_capture();
            } else if (code == VK_DELETE) {
                input::set_bindings(g_capture_pad, a, {});
                stop_capture();
            } else if (!g_capture_pad) {
                input::set_bindings(false, a, {code});
                stop_capture();
            }
            return 0;
        }
        break;
    case WM_TIMER:
        if (wp == kTimerPad && g_capture >= 0 && g_capture_pad) {
            const uint32_t now = input::pad_buttons();
            const uint32_t fresh = now & ~g_pad_held;
            g_pad_held &= now;  // a button let go may be pressed again
            if (fresh) {
                input::set_bindings(true, g_capture, {int(fresh & (~fresh + 1))});  // the lowest new one
                stop_capture();
            }
        }
        return 0;
    case WM_CTLCOLORSTATIC:
        SetBkMode(reinterpret_cast<HDC>(wp), TRANSPARENT);
        return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_WINDOW));
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        break;
    }
    return DefWindowProcA(h, msg, wp, lp);
}

}  // namespace

int WINAPI WinMain(HINSTANCE inst, HINSTANCE, LPSTR, int show) {
    SetProcessDPIAware();
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    char exe[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    g_exe_dir = fs::path(exe).parent_path();
    g_game = read_setting("game", "");
    if (g_game.empty() || !is_game_folder(g_game)) g_game = find_game();
    load_controls();

    HDC screen = GetDC(nullptr);
    g_scale = GetDeviceCaps(screen, LOGPIXELSY) / 96.0;
    ReleaseDC(nullptr, screen);
    NONCLIENTMETRICSA nm{};
    nm.cbSize = sizeof nm;
    SystemParametersInfoA(SPI_GETNONCLIENTMETRICS, sizeof nm, &nm, 0);
    g_font = CreateFontIndirectA(&nm.lfMessageFont);

    WNDCLASSA wc{};
    wc.lpfnWndProc = proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
    wc.lpszClassName = "nsmbw-launcher";
    wc.hIcon = LoadIcon(nullptr, IDI_APPLICATION);
    RegisterClassA(&wc);
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT r{0, 0, S(540), S(72 + input::kActionCount * 28 + 166)};
    AdjustWindowRect(&r, style, FALSE);
    g_main = CreateWindowA("nsmbw-launcher", "NSMBW PC - Launcher", style, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left,
                           r.bottom - r.top, nullptr, nullptr, inst, nullptr);
    if (!g_main) return 1;
    build();
    show_folder();
    show_bindings();
    ShowWindow(g_main, show);
    MSG m;
    while (GetMessageA(&m, nullptr, 0, 0) > 0) {
        // Tab between controls, except while a key is being captured.
        if (g_capture < 0 && IsDialogMessageA(g_main, &m)) continue;
        TranslateMessage(&m);
        DispatchMessageA(&m);
    }
    return 0;
}
