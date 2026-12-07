// See pin_overlay.h. A layered, topmost, click-through window centered on the
// primary display, drawn with GDI (no D3D/Vulkan dependency - the receivers
// are separate processes from the renderer and must not touch its device).

#ifdef _WIN32

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <random>
#include <string>
#include <thread>

#include "pin_overlay.h"

namespace vkr {
namespace {

constexpr wchar_t kClass[] = L"vkrenderPinOverlay";
constexpr int kWidth = 720;
constexpr int kHeight = 300;

std::mutex g_mutex;
HWND g_hwnd = nullptr;
// The UI thread is detached: it owns its own lifetime. A global joinable
// std::thread was a crash in waiting - reassigning it after a failed window
// creation, or destroying it at process exit, calls std::terminate.
std::atomic<bool> g_running{false};
std::wstring g_pin, g_label;

std::wstring widen(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring out((size_t)(n > 0 ? n - 1 : 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, out.data(), n);
    return out;
}

// Renders the overlay. MUST NOT be called with g_mutex held (it reads the
// text under the lock itself; nesting deadlocks - found in testing when the
// second connection attempt hung forever).
void paint(HWND hwnd) {
    std::wstring pin, label;
    {
        std::lock_guard<std::mutex> hold(g_mutex);
        pin = g_pin;
        label = g_label;
    }

    HDC screen = GetDC(nullptr);
    HDC dc = CreateCompatibleDC(screen);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = kWidth;
    bi.bmiHeader.biHeight = -kHeight; // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ oldBmp = SelectObject(dc, bmp);

    // Rounded charcoal panel; premultiplied alpha for UpdateLayeredWindow.
    RECT full{0, 0, kWidth, kHeight};
    HBRUSH bg = CreateSolidBrush(RGB(18, 18, 24));
    FillRect(dc, &full, bg);
    DeleteObject(bg);

    SetBkMode(dc, TRANSPARENT);
    HFONT small = CreateFontW(38, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                              0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    HFONT big = CreateFontW(150, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0,
                            CLEARTYPE_QUALITY, 0, L"Segoe UI");

    std::wstring header = label.empty() ? L"Enter this PIN on your device"
                                        : label + L" - enter this PIN on your device";
    SelectObject(dc, small);
    SetTextColor(dc, RGB(210, 210, 225));
    RECT hr{0, 34, kWidth, 100};
    DrawTextW(dc, header.c_str(), -1, &hr, DT_CENTER | DT_SINGLELINE);

    SelectObject(dc, big);
    SetTextColor(dc, RGB(255, 95, 162)); // vaporwave pink, matches the scene
    RECT pr{0, 96, kWidth, 260};
    DrawTextW(dc, pin.c_str(), -1, &pr, DT_CENTER | DT_SINGLELINE);

    // Opaque alpha everywhere we painted (GDI text leaves alpha at 0).
    auto* px = (unsigned char*)bits;
    for (int i = 0; i < kWidth * kHeight; ++i) px[i * 4 + 3] = 235;

    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int x = work.left + ((work.right - work.left) - kWidth) / 2;
    int y = work.top + (int)(((work.bottom - work.top) - kHeight) * 0.22);
    POINT dst{x, y};
    SIZE size{kWidth, kHeight};
    POINT src{0, 0};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    UpdateLayeredWindow(hwnd, screen, &dst, &size, dc, &src, 0, &blend, ULW_ALPHA);

    DeleteObject(big);
    DeleteObject(small);
    SelectObject(dc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(dc);
    ReleaseDC(nullptr, screen);
}

// Can anyone see windows this process creates? A receiver started from a
// service, a scheduled task without /IT, or an ssh session runs on a
// non-interactive window station: CreateWindowExW still succeeds, but the
// window is on a desktop no one is looking at, so the PIN is never seen.
bool onInteractiveDesktop() {
    HWINSTA ws = GetProcessWindowStation();
    USEROBJECTFLAGS flags{};
    if (!ws || !GetUserObjectInformationW(ws, UOI_FLAGS, &flags, sizeof(flags), nullptr))
        return true; // unknown: do not cry wolf
    return (flags.dwFlags & WSF_VISIBLE) != 0;
}

// Top of the topmost band. A window shown with SW_SHOWNOACTIVATE keeps its old
// z-position, so a topmost fullscreen scene window raised since (the renderer's
// fullscreen windows are topmost) would cover the PIN.
void raise(HWND hwnd) {
    if (!SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                      SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW))
        fprintf(stderr, "pin overlay: SetWindowPos failed (%lu)\n", GetLastError());
}

// All window work happens on the UI thread; other threads only post these.
constexpr UINT kMsgShow = WM_APP + 1;
constexpr UINT kMsgHide = WM_APP + 2;

LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case kMsgShow:
            paint(hwnd);
            ShowWindow(hwnd, SW_SHOWNOACTIVATE);
            raise(hwnd);
            return 0;
        case kMsgHide:
            ShowWindow(hwnd, SW_HIDE);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void uiThread() {
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kClass;
    // Diagnostics, not decoration: the overlay silently failed to appear on a
    // real cast and the failure was invisible - display_pin fired, this thread
    // ran, and no window ever existed. A bare `return` on failure gave nothing
    // to go on, so report WHY.
    if (!RegisterClassExW(&wc)) {
        DWORD e = GetLastError();
        // ERROR_CLASS_ALREADY_EXISTS is fine; anything else is fatal.
        if (e != ERROR_CLASS_ALREADY_EXISTS)
            fprintf(stderr, "pin overlay: RegisterClassExW failed (%lu)\n", e);
    }

    HWND hwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kClass, L"vkrender PIN", WS_POPUP, 0, 0, kWidth, kHeight, nullptr, nullptr,
        wc.hInstance, nullptr);
    if (!hwnd) {
        fprintf(stderr, "pin overlay: CreateWindowExW failed (%lu)\n", GetLastError());
        g_running = false; // let a later attempt retry instead of wedging
        return;
    }
    fprintf(stderr, "pin overlay: window %p created\n", (void*)hwnd);
    if (!onInteractiveDesktop())
        fprintf(stderr, "pin overlay: WARNING - this process is not on the interactive "
                        "desktop, so the PIN window cannot be seen; the PIN is only in "
                        "this log. Start the receiver from the signed-in user's session.\n");
    {
        std::lock_guard<std::mutex> hold(g_mutex);
        g_hwnd = hwnd;
    }
    paint(hwnd);
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    raise(hwnd);

    MSG msg;
    while (g_running.load() && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    {
        std::lock_guard<std::mutex> hold(g_mutex);
        g_hwnd = nullptr;
    }
    DestroyWindow(hwnd);
    UnregisterClassW(kClass, wc.hInstance);
}

} // namespace

bool pinEnabled() {
    const char* v = getenv("VKR_PIN");
    if (!v || !*v) return false;
    return !(strcmp(v, "off") == 0 || strcmp(v, "0") == 0);
}

std::string pinForConnection() {
    const char* v = getenv("VKR_PIN");
    if (!pinEnabled()) return "";
    if (strcmp(v, "auto") == 0 || getenv("VKR_PIN_AUTO")) {
        static std::mt19937 rng((unsigned)GetTickCount64());
        std::uniform_int_distribution<int> d(0, 9999);
        char buf[8];
        snprintf(buf, sizeof(buf), "%04d", d(rng));
        return buf;
    }
    return v; // fixed PIN
}

// Cross-thread rule: callers (protocol threads) only update the text and
// POST to the UI thread. Touching another thread's window directly wedged
// the receiver in testing - the connection thread blocked inside USER32 and
// the HTTP request never completed.
void pinOverlayShow(const std::string& pin, const std::string& label) {
    HWND hwnd = nullptr;
    {
        std::lock_guard<std::mutex> hold(g_mutex);
        g_pin = widen(pin);
        g_label = widen(label);
        hwnd = g_hwnd;
    }
    if (hwnd) {
        PostMessageW(hwnd, kMsgShow, 0, 0);
        return;
    }
    if (!g_running.exchange(true)) std::thread(uiThread).detach();
}

void pinOverlayHide() {
    HWND hwnd;
    {
        std::lock_guard<std::mutex> hold(g_mutex);
        hwnd = g_hwnd;
    }
    if (hwnd) PostMessageW(hwnd, kMsgHide, 0, 0);
}

namespace {

// Is `a` above `b` in z-order? Walk upward from b.
bool above(HWND a, HWND b) {
    for (HWND w = GetWindow(b, GW_HWNDPREV); w; w = GetWindow(w, GW_HWNDPREV))
        if (w == a) return true;
    return false;
}

HWND waitForOverlay(int ms) {
    for (int t = 0; t < ms; t += 20) {
        {
            std::lock_guard<std::mutex> hold(g_mutex);
            if (g_hwnd) return g_hwnd;
        }
        Sleep(20);
    }
    return nullptr;
}

// Shown = the window's own WS_VISIBLE style. IsWindowVisible() also folds in
// whether the desktop itself can be seen, so on a non-interactive window
// station it stays false for a window that is in fact shown.
bool waitShown(HWND hwnd, bool want, int ms) {
    for (int t = 0; t < ms; t += 20) {
        if (((GetWindowLongW(hwnd, GWL_STYLE) & WS_VISIBLE) != 0) == want) return true;
        Sleep(20);
    }
    return false;
}

} // namespace

int pinOverlaySelfTest() {
    int failed = 0;
    auto check = [&](bool ok, const char* what) {
        printf("pin overlay test: %s %s\n", ok ? "PASS" : "FAIL", what);
        if (!ok) ++failed;
    };
    printf("pin overlay test: interactive desktop: %s\n",
           onInteractiveDesktop() ? "yes" : "NO (the window will exist but cannot be seen)");

    pinOverlayShow("1234", "Self-test");
    HWND hwnd = waitForOverlay(3000);
    check(hwnd != nullptr, "window created");
    if (!hwnd) return failed;
    check(waitShown(hwnd, true, 1000), "window shown after show");
    printf("pin overlay test: on screen for a person: %s\n",
           IsWindowVisible(hwnd) ? "yes" : "no (desktop not visible to anyone)");
    check((GetWindowLongW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0, "window is topmost");

    // A topmost, borderless, screen-sized window created AFTER the overlay -
    // the shape of the renderer's fullscreen scene window. It starts above.
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    HWND cover = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                                 L"STATIC", L"vkrender PIN test cover", WS_POPUP, work.left,
                                 work.top, work.right - work.left, work.bottom - work.top,
                                 nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (cover) {
        SetWindowPos(cover, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        check(above(cover, hwnd), "a newer topmost window starts above the overlay");
        pinOverlayShow("5678", "Self-test");
        bool back = false;
        for (int t = 0; t < 1000 && !back; t += 20) { back = above(hwnd, cover); Sleep(20); }
        check(back, "show raises the overlay above it again");
        DestroyWindow(cover);
    } else {
        check(false, "create the covering window");
    }

    for (int i = 0; i < 3; ++i) {
        pinOverlayHide();
        check(waitShown(hwnd, false, 1000), "hidden after hide");
        pinOverlayShow(std::to_string(1000 + i), "Self-test");
        check(waitShown(hwnd, true, 1000), "shown again after show");
    }
    pinOverlayHide();
    printf("pin overlay test: %d failed\n", failed);
    return failed;
}

} // namespace vkr

#endif // _WIN32
