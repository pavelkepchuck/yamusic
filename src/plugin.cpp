#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <atomic>
#include <string>
#include <thread>
#include <algorithm>
#include <cwctype>
#include <utility>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Media.h>
#include <winrt/Windows.Media.Control.h>

#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "windowsapp.lib")

using namespace winrt;
using namespace Windows::Media::Control;

namespace {
constexpr wchar_t kClassName[] = L"NinovMusicWidgetWindow";
constexpr UINT_PTR kPollTimer = 1;
constexpr UINT_PTR kAnimationTimer = 2;
constexpr UINT kPollMs = 850;
constexpr UINT kAnimationFrameMs = 15;
constexpr ULONGLONG kAnimationDurationMs = 230;
constexpr int kCollapsedW = 188, kCollapsedH = 42;
constexpr int kExpandedW = 360, kExpandedH = 112;
constexpr size_t kTextCapacity = 512;

std::atomic<bool> g_running{false};
std::atomic<bool> g_stop{false};
std::atomic<bool> g_mediaPollTraced{false};
HWND g_window = nullptr;
HWND g_gameWindow = nullptr;
bool g_expanded = false;
bool g_animating = false;
int g_currentW = kCollapsedW, g_currentH = kCollapsedH;
int g_animationFromW = kCollapsedW, g_animationFromH = kCollapsedH;
int g_animationToW = kCollapsedW, g_animationToH = kCollapsedH;
ULONGLONG g_animationStart = 0;
bool g_playing = false;
bool g_hasSession = false;
wchar_t g_title[kTextCapacity] = L"Нет активного трека";
wchar_t g_artist[kTextCapacity]{};
GlobalSystemMediaTransportControlsSessionManager g_manager{nullptr};
GlobalSystemMediaTransportControlsSession g_session{nullptr};

void log_event(const std::wstring& message) {
    wchar_t temp[MAX_PATH]{};
    DWORD length = GetTempPathW(MAX_PATH, temp);
    if (!length || length >= MAX_PATH) return;
    std::wstring path(temp, length);
    path += L"ninov_music.log";

    SYSTEMTIME now{};
    GetLocalTime(&now);
    wchar_t prefix[96]{};
    swprintf_s(prefix, L"[%04u-%02u-%02u %02u:%02u:%02u.%03u pid=%lu] ",
        now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute,
        now.wSecond, now.wMilliseconds, GetCurrentProcessId());
    std::wstring line(prefix);
    line += message;
    line += L"\r\n";

    HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(file, line.data(), static_cast<DWORD>(line.size() * sizeof(wchar_t)), &written, nullptr);
    CloseHandle(file);
}

std::wstring clean_text(std::wstring s) {
    s.erase(std::remove_if(s.begin(), s.end(), [](wchar_t c) {
        return c == L'\r' || c == L'\n' || c == 0;
    }), s.end());
    return s;
}

HWND find_game_window() {
    DWORD pid = GetCurrentProcessId();
    struct EnumData { DWORD pid; HWND found; } data{pid, nullptr};
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        auto* d = reinterpret_cast<EnumData*>(lp);
        DWORD owner = 0;
        GetWindowThreadProcessId(h, &owner);
        if (owner == d->pid && IsWindowVisible(h) && GetWindow(h, GW_OWNER) == nullptr) {
            d->found = h;
            return FALSE;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&data));
    return data.found;
}

void set_message(std::wstring title, std::wstring artist, bool playing, bool hasSession, bool trace = false) {
    // This state is owned by the widget/message-loop thread. Keep it in POD
    // buffers: some game launchers map DLLs without initializing CRT globals.
    if (trace) log_event(L"State update: preparing text");
    const std::wstring cleanTitle = clean_text(std::move(title));
    const std::wstring cleanArtist = clean_text(std::move(artist));
    const size_t titleLength = (std::min)(cleanTitle.size(), kTextCapacity - 1);
    const size_t artistLength = (std::min)(cleanArtist.size(), kTextCapacity - 1);
    std::copy_n(cleanTitle.data(), titleLength, g_title);
    g_title[titleLength] = L'\0';
    if (trace) log_event(L"State update: title stored");
    std::copy_n(cleanArtist.data(), artistLength, g_artist);
    g_artist[artistLength] = L'\0';
    if (trace) log_event(L"State update: artist stored");
    g_playing = playing;
    g_hasSession = hasSession;
    if (trace) log_event(L"State update: complete");
}

void poll_media() {
    const bool trace = !g_mediaPollTraced.exchange(true);
    try {
        if (!g_manager) {
            if (trace) log_event(L"Poll: requesting session manager");
            g_manager = GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get();
            if (trace) log_event(L"Poll: session manager ready");
        }
        if (trace) log_event(L"Poll: GetCurrentSession starting");
        auto current = g_manager.GetCurrentSession();
        if (trace) log_event(current ? L"Poll: session returned" : L"Poll: no current session");
        if (!current) {
            g_session = nullptr;
            set_message(L"Нет активного трека", L"", false, false);
            return;
        }
        if (trace) log_event(L"Poll: storing current session");
        g_session = current;
        if (trace) log_event(L"Poll: media properties request starting");
        auto props = current.TryGetMediaPropertiesAsync().get();
        if (trace) log_event(L"Poll: media properties received");
        if (trace) log_event(L"Poll: playback info request starting");
        auto info = current.GetPlaybackInfo();
        if (trace) log_event(L"Poll: playback info received");
        auto status = info.PlaybackStatus();
        bool playing = status == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
        bool active = status != GlobalSystemMediaTransportControlsSessionPlaybackStatus::Stopped &&
                      status != GlobalSystemMediaTransportControlsSessionPlaybackStatus::Closed;
        std::wstring title = props.Title().c_str();
        std::wstring artist = props.Artist().c_str();
        if (trace) log_event(L"Poll: metadata read");
        if (trace) log_event(L"Poll: defaulting empty title if needed");
        if (title.empty()) title = L"Неизвестный трек";
        if (trace) log_event(L"Poll: updating widget state");
        set_message(title, artist, playing, active, trace);
        if (trace) log_event(L"Poll: widget state updated");
    } catch (...) {
        static std::atomic<bool> reported{false};
        if (!reported.exchange(true)) log_event(L"Media session polling failed");
        set_message(L"Медиа недоступны", L"Проверьте Windows Media Session", false, false);
    }
}

bool should_show_widget() {
    return g_hasSession; // Keep the capsule visible while paused so playback can be resumed.
}

void send_transport(int action) {
    try {
        if (!g_session) return;
        if (action == 0) g_session.TrySkipPreviousAsync().get();
        else if (action == 1) {
            auto info = g_session.GetPlaybackInfo();
            bool playing = info && info.PlaybackStatus() == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
            if (playing) g_session.TryPauseAsync().get();
            else g_session.TryPlayAsync().get();
        } else if (action == 2) g_session.TrySkipNextAsync().get();
    } catch (...) {}
    poll_media();
}

void rounded_rect(HDC dc, RECT r, int radius, COLORREF color) {
    HBRUSH brush = CreateSolidBrush(color);
    HPEN pen = CreatePen(PS_SOLID, 1, color);
    auto oldBrush = SelectObject(dc, brush);
    auto oldPen = SelectObject(dc, pen);
    RoundRect(dc, r.left, r.top, r.right, r.bottom, radius, radius);
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(brush);
    DeleteObject(pen);
}

void draw_text(HDC dc, const std::wstring& text, RECT r, int size, COLORREF color, UINT flags = DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS) {
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, color);
    HFONT font = CreateFontW(-size, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    auto old = SelectObject(dc, font);
    DrawTextW(dc, text.c_str(), -1, &r, flags);
    SelectObject(dc, old);
    DeleteObject(font);
}

void draw_triangle(HDC dc, POINT a, POINT b, POINT c, COLORREF color) {
    POINT points[] = { a, b, c };
    HBRUSH brush = CreateSolidBrush(color);
    HPEN pen = CreatePen(PS_SOLID, 1, color);
    HGDIOBJ oldBrush = SelectObject(dc, brush);
    HGDIOBJ oldPen = SelectObject(dc, pen);
    Polygon(dc, points, 3);
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(brush);
    DeleteObject(pen);
}

void draw_transport_icon(HDC dc, RECT area, int kind, COLORREF color) {
    const int cx = (area.left + area.right) / 2;
    const int cy = (area.top + area.bottom) / 2;
    if (kind == 0) { // previous
        RECT bar{cx - 10, cy - 8, cx - 7, cy + 8};
        rounded_rect(dc, bar, 2, color);
        draw_triangle(dc, POINT{cx + 6, cy - 9}, POINT{cx - 5, cy}, POINT{cx + 6, cy + 9}, color);
    } else if (kind == 1) { // play / pause
        if (g_playing) {
            rounded_rect(dc, RECT{cx - 6, cy - 9, cx - 1, cy + 9}, 2, color);
            rounded_rect(dc, RECT{cx + 2, cy - 9, cx + 7, cy + 9}, 2, color);
        } else {
            draw_triangle(dc, POINT{cx - 6, cy - 10}, POINT{cx + 9, cy}, POINT{cx - 6, cy + 10}, color);
        }
    } else { // next
        draw_triangle(dc, POINT{cx - 6, cy - 9}, POINT{cx + 5, cy}, POINT{cx - 6, cy + 9}, color);
        rounded_rect(dc, RECT{cx + 7, cy - 8, cx + 10, cy + 8}, 2, color);
    }
}

void update_window_region() {
    if (!g_window) return;
    const int diameter = (std::min)(g_currentH, 56);
    HRGN region = CreateRoundRectRgn(0, 0, g_currentW + 1, g_currentH + 1, diameter, diameter);
    if (region && !SetWindowRgn(g_window, region, TRUE)) DeleteObject(region);
}

void position_window() {
    if (!g_window) return;
    if (!g_gameWindow || !IsWindow(g_gameWindow)) g_gameWindow = find_game_window();
    RECT r{};
    int width = g_currentW;
    int height = g_currentH;
    if (g_gameWindow && GetClientRect(g_gameWindow, &r)) {
        POINT p{0, 0};
        ClientToScreen(g_gameWindow, &p);
        int x = p.x + ((r.right - r.left) - width) / 2;
        int y = p.y + 12;
        SetWindowPos(g_window, HWND_TOPMOST, x, y, width, height, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    } else {
        int x = (GetSystemMetrics(SM_CXSCREEN) - width) / 2;
        SetWindowPos(g_window, HWND_TOPMOST, x, 12, width, height, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
    update_window_region();
}

void begin_animation(bool expand) {
    if (!g_window) return;
    g_expanded = expand;
    g_animationFromW = g_currentW;
    g_animationFromH = g_currentH;
    g_animationToW = expand ? kExpandedW : kCollapsedW;
    g_animationToH = expand ? kExpandedH : kCollapsedH;
    g_animationStart = GetTickCount64();
    g_animating = true;
    SetTimer(g_window, kAnimationTimer, kAnimationFrameMs, nullptr);
}

void animate_window() {
    if (!g_animating || !g_window) return;
    const ULONGLONG elapsed = GetTickCount64() - g_animationStart;
    const double t = (std::min)(1.0, static_cast<double>(elapsed) / kAnimationDurationMs);
    const double eased = t * t * (3.0 - 2.0 * t);
    g_currentW = static_cast<int>(g_animationFromW + (g_animationToW - g_animationFromW) * eased + 0.5);
    g_currentH = static_cast<int>(g_animationFromH + (g_animationToH - g_animationFromH) * eased + 0.5);
    position_window();
    InvalidateRect(g_window, nullptr, FALSE);
    if (t >= 1.0) {
        g_currentW = g_animationToW;
        g_currentH = g_animationToH;
        g_animating = false;
        KillTimer(g_window, kAnimationTimer);
        position_window();
    }
}

void paint_widget(HWND hwnd) {
    PAINTSTRUCT ps{};
    HDC dc = BeginPaint(hwnd, &ps);
    RECT client{};
    GetClientRect(hwnd, &client);
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bmp = CreateCompatibleBitmap(dc, client.right, client.bottom);
    auto oldBmp = SelectObject(mem, bmp);

    HBRUSH bg = CreateSolidBrush(RGB(9, 11, 16));
    FillRect(mem, &client, bg);
    DeleteObject(bg);
    rounded_rect(mem, client, 28, RGB(9, 11, 16));

    std::wstring title(g_title), artist(g_artist);
    bool playing = g_playing, has = g_hasSession;

    const bool expandedVisual = g_currentH > kCollapsedH + 16;
    if (!expandedVisual) {
        RECT dot{18, 15, 30, 27};
        HBRUSH db = CreateSolidBrush(has ? (playing ? RGB(45, 220, 160) : RGB(245, 180, 70)) : RGB(100, 105, 115));
        FillRect(mem, &dot, db); DeleteObject(db);
        RECT tr{42, 4, client.right - 15, client.bottom - 4};
        draw_text(mem, has ? title : L"ninov.music", tr, 15, RGB(245, 247, 250));
    } else {
        RECT head{18, 8, client.right - 18, 32};
        draw_text(mem, title, head, 15, RGB(248, 249, 252));
        RECT sub{18, 31, client.right - 18, 52};
        draw_text(mem, artist.empty() ? (has ? L" " : L"Ожидание воспроизведения") : artist, sub, 12, RGB(150, 160, 174));
        const int cy = 80;
        rounded_rect(mem, RECT{client.right/2-91, cy-18, client.right/2-43, cy+18}, 12, RGB(27, 31, 40));
        rounded_rect(mem, RECT{client.right/2-24, cy-18, client.right/2+24, cy+18}, 12, RGB(35, 105, 220));
        rounded_rect(mem, RECT{client.right/2+43, cy-18, client.right/2+91, cy+18}, 12, RGB(27, 31, 40));
        RECT prev{client.right/2-91, cy-17, client.right/2-43, cy+17};
        RECT toggle{client.right/2-24, cy-17, client.right/2+24, cy+17};
        RECT next{client.right/2+43, cy-17, client.right/2+91, cy+17};
        draw_transport_icon(mem, prev, 0, RGB(235, 239, 245));
        draw_transport_icon(mem, toggle, 1, RGB(255, 255, 255));
        draw_transport_icon(mem, next, 2, RGB(235, 239, 245));
    }

    BitBlt(dc, 0, 0, client.right, client.bottom, mem, 0, 0, SRCCOPY);
    SelectObject(mem, oldBmp);
    DeleteObject(bmp);
    DeleteDC(mem);
    EndPaint(hwnd, &ps);
}

LRESULT CALLBACK widget_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_PAINT: paint_widget(hwnd); return 0;
    case WM_TIMER:
        if (wp == kAnimationTimer) {
            animate_window();
        } else if (wp == kPollTimer) {
            poll_media();
            bool visible = should_show_widget();
            if (!visible && !g_expanded) ShowWindow(hwnd, SW_HIDE);
            else {
                position_window();
                ShowWindow(hwnd, SW_SHOWNOACTIVATE);
            }
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_LBUTTONUP: {
        if (g_animating) return 0;
        POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        if (!g_expanded) {
            begin_animation(true);
        } else {
            int mid = kExpandedW / 2;
            if (p.y >= 58 && p.y <= 105) {
                if (p.x < mid - 34) send_transport(0);
                else if (p.x > mid + 34) send_transport(2);
                else send_transport(1);
            } else {
                begin_animation(false);
            }
        }
        InvalidateRect(hwnd, nullptr, TRUE);
        return 0;
    }
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_CLOSE: DestroyWindow(hwnd); return 0;
    case WM_DESTROY:
        KillTimer(hwnd, kPollTimer);
        KillTimer(hwnd, kAnimationTimer);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

DWORD WINAPI plugin_thread_impl(void*) {
    log_event(L"Worker entered");
    bool apartment_initialized = false;
    try {
        // Media-session async operations are synchronously waited on below; use MTA
        // so C++/WinRT .get() does not block a single-threaded apartment.
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        apartment_initialized = true;
        log_event(L"WinRT MTA initialized");
        g_manager = GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get();
        log_event(L"Media session manager acquired");
    } catch (...) {
        log_event(L"WinRT/media manager initialization failed");
    }
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = widget_proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kClassName;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        log_event(L"RegisterClassExW failed");
    }

    g_gameWindow = find_game_window();
    g_window = CreateWindowExW(WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kClassName, L"ninov.music", WS_POPUP, 0, 0, kCollapsedW, kCollapsedH,
        nullptr, nullptr, wc.hInstance, nullptr);
    log_event(g_window ? L"Widget window created" : L"CreateWindowExW failed");
    if (g_window) {
        BOOL layered = SetLayeredWindowAttributes(g_window, 0, 246, LWA_ALPHA);
        log_event(layered ? L"Layered window configured" : L"SetLayeredWindowAttributes failed");
        UINT_PTR timer = SetTimer(g_window, kPollTimer, kPollMs, nullptr);
        log_event(timer ? L"Poll timer started" : L"SetTimer failed");
        log_event(L"Initial media poll starting");
        poll_media();
        log_event(L"Initial media poll finished");
        log_event(L"Initial window positioning starting");
        position_window();
        log_event(L"Initial window positioning finished");
        ShowWindow(g_window, SW_HIDE);
        log_event(L"Widget window initialized");
        MSG msg{};
        while (!g_stop.load() && GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (IsWindow(g_window)) DestroyWindow(g_window);
        g_window = nullptr;
    }
    if (apartment_initialized) winrt::uninit_apartment();
    g_running = false;
    log_event(L"Worker exited");
    return 0;
}

int plugin_worker_exception_filter(DWORD exceptionCode) {
    wchar_t detail[96]{};
    swprintf_s(detail, L"Structured exception 0x%08lX in plugin worker; worker stopped",
        static_cast<unsigned long>(exceptionCode));
    log_event(detail);
    return EXCEPTION_EXECUTE_HANDLER;
}

DWORD WINAPI plugin_thread(void* context) {
    __try {
        return plugin_thread_impl(context);
    } __except (plugin_worker_exception_filter(GetExceptionCode())) {
        g_running = false;
        return 1;
    }
}

void start_plugin() {
    bool expected = false;
    if (!g_running.compare_exchange_strong(expected, true)) return;
    g_stop = false;
    log_event(L"Plugin start requested");
    HANDLE h = CreateThread(nullptr, 0, plugin_thread, nullptr, 0, nullptr);
    if (h) CloseHandle(h);
    else {
        g_running = false;
        log_event(L"CreateThread failed");
    }
}

#ifdef NINOV_LAUNCHER_DLL
DWORD WINAPI delayed_plugin_start(void*) {
    // Give the injector and game startup a moment to finish before creating
    // the WinRT/media worker and overlay window inside the game process.
    Sleep(5000);
    log_event(L"Launcher DLL delay elapsed");
    start_plugin();
    return 0;
}
#endif
}

extern "C" __declspec(dllexport) void __stdcall InitializePlugin() { start_plugin(); }
extern "C" __declspec(dllexport) void __stdcall ShutdownPlugin() {
    g_stop = true;
    if (g_window) PostMessageW(g_window, WM_CLOSE, 0, 0);
}

#if defined(NINOV_ASI) || defined(NINOV_LAUNCHER_DLL)
BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(instance);
#ifdef NINOV_LAUNCHER_DLL
        // Keep DllMain minimal; defer startup until the game/injector settles.
        HANDLE h = CreateThread(nullptr, 0, delayed_plugin_start, nullptr, 0, nullptr);
        if (h) CloseHandle(h);
#else
        // Keep DllMain minimal: defer WinRT and UI initialization to a worker thread.
        start_plugin();
#endif
    } else if (reason == DLL_PROCESS_DETACH) {
        g_stop = true;
    }
    return TRUE;
}
#endif
