#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <mmsystem.h>
#include <atomic>
#include <string>
#include <thread>
#include <algorithm>
#include <cwctype>
#include <utility>
#include <cmath>
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <appmodel.h>
#include <vector>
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
constexpr UINT_PTR kVizTimer = 3;
constexpr UINT_PTR kNoticeTimer = 4;
constexpr UINT kPollMs = 850;
constexpr UINT kAnimationFrameMs = 16;
constexpr UINT kVizMs = 16;
constexpr UINT kNoticeCheckMs = 80;
constexpr ULONGLONG kAnimationDurationMs = 230;
constexpr ULONGLONG kNoticeDurationMs = 4200;
constexpr int kCollapsedW = 188, kCollapsedH = 42;
constexpr int kExpandedW = 360, kExpandedH = 154;
constexpr size_t kTextCapacity = 512;
constexpr int kVolumeTrackLeft = 72, kVolumeTrackRight = 292, kVolumeTrackY = 132;

std::atomic<bool> g_running{false};
std::atomic<bool> g_stop{false};
std::atomic<bool> g_mediaPollTraced{false};
HWND g_window = nullptr;
HWND g_gameWindow = nullptr;
bool g_expanded = false;
bool g_animating = false;
bool g_animationTimerResolution = false;
bool g_vizTimerResolution = false;
bool g_noticeActive = false;
ULONGLONG g_noticeUntil = 0;
int g_currentW = kCollapsedW, g_currentH = kCollapsedH;
int g_animationFromW = kCollapsedW, g_animationFromH = kCollapsedH;
int g_animationToW = kCollapsedW, g_animationToH = kCollapsedH;
ULONGLONG g_animationStart = 0;
bool g_playing = false;
bool g_hasSession = false;
bool g_marqueeNeeded = false;
ULONGLONG g_marqueeStart = 0;
bool g_volumeDragging = false;
bool g_volumeAvailable = false;
bool g_volumeSetErrorLogged = false;
float g_volume = 0.5f;
ISimpleAudioVolume* g_musicVolumeControl = nullptr;
wchar_t g_loggedVolumeAppId[kTextCapacity]{};
bool g_volumeMatchLogged = false;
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

std::wstring lowercase(std::wstring value) {
    std::transform(value.begin(), value.end(), value.begin(), [](wchar_t c) {
        return static_cast<wchar_t>(std::towlower(c));
    });
    return value;
}

bool contains_ordinal_ci(const std::wstring& text, const std::wstring& needle) {
    if (needle.empty() || needle.size() > text.size()) return false;
    const int length = static_cast<int>(needle.size());
    for (size_t i = 0; i + needle.size() <= text.size(); ++i) {
        if (CompareStringOrdinal(text.data() + i, length, needle.data(), length, TRUE) == CSTR_EQUAL)
            return true;
    }
    return false;
}

bool media_identity_matches_text(const std::wstring& text, const std::wstring& appId) {
    const std::wstring normalizedAppId = lowercase(appId);
    if (normalizedAppId.find(L"yandex") != std::wstring::npos &&
        (contains_ordinal_ci(text, L"яндекс") || contains_ordinal_ci(text, L"yandex"))) return true;
    if (normalizedAppId.find(L"spotify") != std::wstring::npos &&
        contains_ordinal_ci(text, L"spotify")) return true;

    size_t start = 0;
    while (start < normalizedAppId.size()) {
        const size_t end = normalizedAppId.find_first_of(L"._!-", start);
        const size_t tokenEnd = end == std::wstring::npos ? normalizedAppId.size() : end;
        const std::wstring token = normalizedAppId.substr(start, tokenEnd - start);
        const bool genericToken = token == L"music" || token == L"desktop" || token == L"application" ||
            token == L"app" || token == L"player";
        if (token.size() >= 4 && !genericToken && contains_ordinal_ci(text, token)) return true;
        start = tokenEnd + 1;
    }
    return false;
}

std::wstring process_image_path(DWORD pid) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return {};
    wchar_t path[MAX_PATH]{};
    DWORD length = MAX_PATH;
    std::wstring result;
    if (QueryFullProcessImageNameW(process, 0, path, &length)) result.assign(path, length);
    CloseHandle(process);
    return result;
}

bool process_matches_media_app(DWORD pid, const std::wstring& appId) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return false;

    bool matches = false;
    UINT32 appIdLength = 0;
    LONG appIdResult = GetApplicationUserModelId(process, &appIdLength, nullptr);
    if (appIdResult == ERROR_INSUFFICIENT_BUFFER && appIdLength > 0) {
        std::vector<wchar_t> processAppId(appIdLength);
        if (GetApplicationUserModelId(process, &appIdLength, processAppId.data()) == ERROR_SUCCESS) {
            matches = lowercase(processAppId.data()) == lowercase(appId);
        }
    }

    if (!matches) {
        const std::wstring imagePath = process_image_path(pid);
        // Yandex's AUMID is Russian, while the install directory uses the
        // stable ASCII product name. Match the full path before reducing it
        // to the localized executable filename.
        matches = media_identity_matches_text(imagePath, appId);
        std::wstring executable = imagePath;
        const size_t slash = executable.find_last_of(L"\\/");
        executable = executable.substr(slash == std::wstring::npos ? 0 : slash + 1);
        const size_t dot = executable.find_last_of(L'.');
        if (dot != std::wstring::npos) executable.resize(dot);
        if (!matches) matches = media_identity_matches_text(executable, appId);
    }
    CloseHandle(process);
    return matches;
}

bool session_matches_media_app(IAudioSessionControl* control, DWORD pid, const std::wstring& appId,
    bool trace) {
    if (pid && process_matches_media_app(pid, appId)) {
        if (trace) log_event(L"Audio session matched by owning process");
        return true;
    }

    LPWSTR displayName = nullptr;
    LPWSTR iconPath = nullptr;
    bool matches = false;
    if (SUCCEEDED(control->GetDisplayName(&displayName)) && displayName) {
        const std::wstring display(displayName);
        matches = media_identity_matches_text(display, appId);
        if (trace) log_event(std::wstring(L"Audio session display: ") + display);
        CoTaskMemFree(displayName);
    }
    if (!matches && SUCCEEDED(control->GetIconPath(&iconPath)) && iconPath) {
        const std::wstring path(iconPath);
        matches = media_identity_matches_text(path, appId);
        if (trace) log_event(std::wstring(L"Audio session icon path: ") + path);
        CoTaskMemFree(iconPath);
    } else if (iconPath) {
        CoTaskMemFree(iconPath);
    }
    return matches;
}

ISimpleAudioVolume* find_media_app_volume(const std::wstring& appId, bool trace) {
    IMMDeviceEnumerator* enumerator = nullptr;
    IMMDeviceCollection* devices = nullptr;
    ISimpleAudioVolume* best = nullptr;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&enumerator));
    if (SUCCEEDED(hr)) hr = enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devices);
    if (SUCCEEDED(hr)) {
        UINT deviceCount = 0;
        if (SUCCEEDED(devices->GetCount(&deviceCount))) {
            bool foundActive = false;
            for (UINT d = 0; d < deviceCount && !foundActive; ++d) {
                IMMDevice* device = nullptr;
                IAudioSessionManager2* manager = nullptr;
                IAudioSessionEnumerator* sessions = nullptr;
                if (FAILED(devices->Item(d, &device)) || !device) continue;
                HRESULT deviceHr = device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL,
                    nullptr, reinterpret_cast<void**>(&manager));
                if (SUCCEEDED(deviceHr)) deviceHr = manager->GetSessionEnumerator(&sessions);
                if (SUCCEEDED(deviceHr)) {
                    int sessionCount = 0;
                    if (SUCCEEDED(sessions->GetCount(&sessionCount))) {
                        for (int i = 0; i < sessionCount; ++i) {
                            IAudioSessionControl* control = nullptr;
                            if (FAILED(sessions->GetSession(i, &control)) || !control) continue;
                            AudioSessionState state = AudioSessionStateExpired;
                            control->GetState(&state);
                            IAudioSessionControl2* control2 = nullptr;
                            DWORD pid = 0;
                            if (SUCCEEDED(control->QueryInterface(IID_PPV_ARGS(&control2))) && control2) {
                                control2->GetProcessId(&pid);
                            }
                            if (trace && state != AudioSessionStateExpired) {
                                std::wstring candidate = L"Audio session PID=" + std::to_wstring(pid) +
                                    L" state=" + std::to_wstring(static_cast<int>(state));
                                const std::wstring image = process_image_path(pid);
                                if (!image.empty()) candidate += L" image=" + image;
                                log_event(candidate);
                            }

                            ISimpleAudioVolume* simple = nullptr;
                            const bool matches = state != AudioSessionStateExpired &&
                                session_matches_media_app(control, pid, appId, trace);
                            if (matches) {
                                const HRESULT volumeHr = control->QueryInterface(IID_PPV_ARGS(&simple));
                                if (trace) log_event(SUCCEEDED(volumeHr)
                                    ? L"Audio session matched and volume interface acquired"
                                    : L"Audio session matched but volume interface query failed");
                            }
                            if (control2) control2->Release();
                            control->Release();
                            if (!simple) continue;
                            if (state == AudioSessionStateActive) {
                                if (best) best->Release();
                                best = simple;
                                foundActive = true;
                                break;
                            }
                            if (!best) best = simple;
                            else simple->Release();
                        }
                    }
                }
                if (sessions) sessions->Release();
                if (manager) manager->Release();
                device->Release();
            }
        }
    }
    if (devices) devices->Release();
    if (enumerator) enumerator->Release();
    return best;
}

bool get_media_app_volume(float& value) {
    if (!g_musicVolumeControl) return false;
    return SUCCEEDED(g_musicVolumeControl->GetMasterVolume(&value));
}

bool set_media_app_volume(float value) {
    if (!g_musicVolumeControl) return false;
    return SUCCEEDED(g_musicVolumeControl->SetMasterVolume((std::clamp)(value, 0.0f, 1.0f), nullptr));
}

void refresh_volume_state() {
    float value = g_volume;
    if (g_musicVolumeControl) {
        g_musicVolumeControl->Release();
        g_musicVolumeControl = nullptr;
    }
    try {
        if (g_session) {
            const std::wstring appId = g_session.SourceAppUserModelId().c_str();
            if (wcscmp(g_loggedVolumeAppId, appId.c_str()) != 0) {
                const size_t length = (std::min)(appId.size(), kTextCapacity - 1);
                std::copy_n(appId.data(), length, g_loggedVolumeAppId);
                g_loggedVolumeAppId[length] = L'\0';
                g_volumeMatchLogged = false;
            }
            g_musicVolumeControl = find_media_app_volume(appId, !g_volumeMatchLogged);
            if (!g_volumeMatchLogged) {
                log_event(std::wstring(L"Volume source app ID: ") + appId);
                log_event(g_musicVolumeControl
                    ? L"Volume: matching music app audio session found"
                    : L"Volume: no matching music app audio session; slider unavailable");
                g_volumeMatchLogged = true;
            }
        }
    } catch (...) {
        g_musicVolumeControl = nullptr;
    }
    g_volumeAvailable = get_media_app_volume(value);
    if (g_volumeAvailable) g_volume = value;
}

std::wstring clean_text(std::wstring s) {
    s.erase(std::remove_if(s.begin(), s.end(), [](wchar_t c) {
        return c == L'\r' || c == L'\n' || c == 0;
    }), s.end());
    return s;
}

HWND find_game_window() {
    DWORD pid = GetCurrentProcessId();
    struct EnumData { DWORD pid; HWND excluded; HWND found; long long area; } data{pid, g_window, nullptr, 0};
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        auto* d = reinterpret_cast<EnumData*>(lp);
        DWORD owner = 0;
        GetWindowThreadProcessId(h, &owner);
        if (owner != d->pid || h == d->excluded || !IsWindowVisible(h) || GetWindow(h, GW_OWNER) != nullptr)
            return TRUE;
        if ((GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) != 0) return TRUE;
        RECT r{};
        if (!GetClientRect(h, &r)) return TRUE;
        const long long area = static_cast<long long>(r.right - r.left) * (r.bottom - r.top);
        if (area > d->area) {
            d->area = area;
            d->found = h;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&data));
    return data.found;
}

void refresh_game_window() {
    // Re-scan periodically because some game launchers replace the main HWND.
    g_gameWindow = find_game_window();
}

void set_message(std::wstring title, std::wstring artist, bool playing, bool hasSession, bool trace = false) {
    // This state is owned by the widget/message-loop thread. Keep it in POD
    // buffers: some game launchers map DLLs without initializing CRT globals.
    if (trace) log_event(L"State update: preparing text");
    const std::wstring cleanTitle = clean_text(std::move(title));
    const std::wstring cleanArtist = clean_text(std::move(artist));
    if (wcscmp(g_title, cleanTitle.c_str()) != 0) g_marqueeStart = GetTickCount64();
    const size_t titleLength = (std::min)(cleanTitle.size(), kTextCapacity - 1);
    const size_t artistLength = (std::min)(cleanArtist.size(), kTextCapacity - 1);
    std::copy_n(cleanTitle.data(), titleLength, g_title);
    g_title[titleLength] = L'\0';
    if (trace) log_event(L"State update: title stored");
    std::copy_n(cleanArtist.data(), artistLength, g_artist);
    g_artist[artistLength] = L'\0';
    if (trace) log_event(L"State update: artist stored");
    if (playing && !g_vizTimerResolution && timeBeginPeriod(1) == TIMERR_NOERROR)
        g_vizTimerResolution = true;
    else if (!playing && g_vizTimerResolution) {
        timeEndPeriod(1);
        g_vizTimerResolution = false;
    }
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
            if (g_musicVolumeControl) {
                g_musicVolumeControl->Release();
                g_musicVolumeControl = nullptr;
            }
            g_volumeAvailable = false;
            g_loggedVolumeAppId[0] = L'\0';
            g_volumeMatchLogged = false;
            set_message(L"Нет активного трека", L"", false, false);
            return;
        }
        if (trace) log_event(L"Poll: storing current session");
        g_session = current;
        refresh_volume_state();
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
        if (g_musicVolumeControl) {
            g_musicVolumeControl->Release();
            g_musicVolumeControl = nullptr;
        }
        g_volumeAvailable = false;
        g_loggedVolumeAppId[0] = L'\0';
        g_volumeMatchLogged = false;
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

bool draw_marquee_text(HDC dc, const std::wstring& text, RECT area, int size, COLORREF color) {
    if (text.empty()) return false;
    HFONT font = CreateFontW(-size, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    if (!font) return false;
    HGDIOBJ oldFont = SelectObject(dc, font);
    SIZE extent{};
    const int textLength = static_cast<int>(text.size());
    if (!GetTextExtentPoint32W(dc, text.c_str(), textLength, &extent)) {
        SelectObject(dc, oldFont);
        DeleteObject(font);
        return false;
    }
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, color);
    const int available = area.right - area.left;
    if (extent.cx <= available) {
        DrawTextW(dc, text.c_str(), -1, &area, DT_SINGLELINE | DT_VCENTER);
        SelectObject(dc, oldFont);
        DeleteObject(font);
        return false;
    }

    TEXTMETRICW metrics{};
    GetTextMetricsW(dc, &metrics);
    const int y = area.top + ((area.bottom - area.top) - metrics.tmHeight) / 2;
    constexpr int gap = 48;
    constexpr ULONGLONG pixelsPerSecond = 32;
    const int period = extent.cx + gap;
    const ULONGLONG elapsed = GetTickCount64() - g_marqueeStart;
    const int offset = static_cast<int>(((elapsed * pixelsPerSecond) / 1000) % period);
    const int saved = SaveDC(dc);
    if (saved) IntersectClipRect(dc, area.left, area.top, area.right, area.bottom);
    const int firstX = area.left - offset;
    TextOutW(dc, firstX, y, text.c_str(), textLength);
    TextOutW(dc, firstX + period, y, text.c_str(), textLength);
    if (saved) RestoreDC(dc, saved);
    SelectObject(dc, oldFont);
    DeleteObject(font);
    return true;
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

void draw_volume_icon(HDC dc) {
    const COLORREF color = RGB(213, 220, 231);
    POINT speaker[] = {
        {37, kVolumeTrackY - 4}, {42, kVolumeTrackY - 4},
        {51, kVolumeTrackY - 11}, {51, kVolumeTrackY + 11},
        {42, kVolumeTrackY + 4}, {37, kVolumeTrackY + 4}
    };
    HBRUSH brush = CreateSolidBrush(color);
    HPEN pen = CreatePen(PS_SOLID, 1, color);
    HGDIOBJ oldBrush = SelectObject(dc, brush);
    HGDIOBJ oldPen = SelectObject(dc, pen);
    Polygon(dc, speaker, 6);
    POINT wave1[] = {{54, kVolumeTrackY - 5}, {58, kVolumeTrackY}, {54, kVolumeTrackY + 5}};
    POINT wave2[] = {{57, kVolumeTrackY - 9}, {63, kVolumeTrackY}, {57, kVolumeTrackY + 9}};
    Polyline(dc, wave1, 3);
    Polyline(dc, wave2, 3);
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(brush);
    DeleteObject(pen);
}

void draw_volume_control(HDC dc, int width) {
    draw_volume_icon(dc);

    const int right = (std::min)(kVolumeTrackRight, width - 70);
    RECT track{ kVolumeTrackLeft, kVolumeTrackY - 2, right, kVolumeTrackY + 2 };
    rounded_rect(dc, track, 4, RGB(63, 69, 80));
    const int fill = kVolumeTrackLeft + static_cast<int>((right - kVolumeTrackLeft) * g_volume);
    rounded_rect(dc, RECT{kVolumeTrackLeft, kVolumeTrackY - 2, fill, kVolumeTrackY + 2}, 4,
        g_volumeAvailable ? RGB(80, 150, 255) : RGB(105, 111, 122));
    const COLORREF knobColor = g_volumeAvailable ? RGB(245, 247, 250) : RGB(133, 141, 153);
    HBRUSH knobBrush = CreateSolidBrush(knobColor);
    HPEN knobPen = CreatePen(PS_SOLID, 1, knobColor);
    HGDIOBJ oldBrush = SelectObject(dc, knobBrush);
    HGDIOBJ oldPen = SelectObject(dc, knobPen);
    Ellipse(dc, fill - 6, kVolumeTrackY - 6, fill + 6, kVolumeTrackY + 6);
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(knobBrush);
    DeleteObject(knobPen);

    std::wstring label = L"N/A";
    if (g_volumeAvailable)
        label = std::to_wstring(static_cast<int>(g_volume * 100.0f + 0.5f)) + L"%";
    draw_text(dc, label, RECT{right + 9, kVolumeTrackY - 10, width - 12, kVolumeTrackY + 10},
        11, RGB(180, 188, 201));
}

void draw_equalizer(HDC dc) {
    const ULONGLONG now = GetTickCount64();
    const int centerY = kCollapsedH / 2;
    for (int i = 0; i < 5; ++i) {
        double wave = g_playing
            ? (std::sin(static_cast<double>(now) * 0.008 + i * 1.15) + 1.0) * 0.5
            : 0.0;
        int height = g_playing ? 5 + static_cast<int>(wave * 16.0) : 4;
        int x = 148 + i * 6;
        COLORREF color = g_playing ? RGB(76, 205, 158) : RGB(91, 101, 112);
        rounded_rect(dc, RECT{x, centerY - height / 2, x + 4, centerY + (height + 1) / 2}, 3, color);
    }
}

void update_volume_from_x(int x) {
    const float fraction = static_cast<float>(x - kVolumeTrackLeft) /
        static_cast<float>(kVolumeTrackRight - kVolumeTrackLeft);
    g_volume = (std::clamp)(fraction, 0.0f, 1.0f);
    g_volumeAvailable = set_media_app_volume(g_volume);
    if (!g_volumeAvailable && !g_volumeSetErrorLogged) {
        log_event(L"Volume: SetMasterVolume failed for matched music session");
        g_volumeSetErrorLogged = true;
    } else if (g_volumeAvailable) {
        g_volumeSetErrorLogged = false;
    }
    InvalidateRect(g_window, nullptr, FALSE);
}

void update_window_region() {
    if (!g_window) return;
    const int diameter = (std::min)(g_currentH, 56);
    HRGN region = CreateRoundRectRgn(0, 0, g_currentW + 1, g_currentH + 1, diameter, diameter);
    if (region && !SetWindowRgn(g_window, region, FALSE)) DeleteObject(region);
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
        SetWindowPos(g_window, HWND_TOPMOST, x, y, width, height,
            SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOREDRAW);
    } else {
        int x = (GetSystemMetrics(SM_CXSCREEN) - width) / 2;
        SetWindowPos(g_window, HWND_TOPMOST, x, 12, width, height,
            SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOREDRAW);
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
    if (!g_animationTimerResolution && timeBeginPeriod(1) == TIMERR_NOERROR)
        g_animationTimerResolution = true;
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
        if (g_animationTimerResolution) {
            timeEndPeriod(1);
            g_animationTimerResolution = false;
        }
        position_window();
        if (!g_expanded && !g_noticeActive && !should_show_widget())
            ShowWindow(g_window, SW_HIDE);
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
    g_marqueeNeeded = false;

    const bool expandedVisual = g_currentH > kCollapsedH + 16;
    if (!expandedVisual) {
        RECT dot{18, 15, 30, 27};
        HBRUSH db = CreateSolidBrush(has ? (playing ? RGB(45, 220, 160) : RGB(245, 180, 70)) : RGB(100, 105, 115));
        HPEN dp = CreatePen(PS_SOLID, 1, has ? (playing ? RGB(45, 220, 160) : RGB(245, 180, 70)) : RGB(100, 105, 115));
        HGDIOBJ oldDotBrush = SelectObject(mem, db);
        HGDIOBJ oldDotPen = SelectObject(mem, dp);
        Ellipse(mem, dot.left, dot.top, dot.right, dot.bottom);
        SelectObject(mem, oldDotBrush);
        SelectObject(mem, oldDotPen);
        DeleteObject(db);
        DeleteObject(dp);
        RECT tr{42, 4, client.right - 48, client.bottom - 4};
        g_marqueeNeeded = draw_marquee_text(mem, has ? title : L"ninov.music", tr, 15, RGB(245, 247, 250));
        draw_equalizer(mem);
    } else if (g_noticeActive) {
        draw_text(mem, L"[ninov_music] plugin loaded.", RECT{20, 22, client.right - 20, 48},
            15, RGB(248, 249, 252));
        draw_text(mem, L"creator: Pavel_Ninov.", RECT{20, 54, client.right - 20, 77},
            12, RGB(177, 187, 201));
        draw_text(mem, L"web: ninov.space.", RECT{20, 79, client.right - 20, 102},
            12, RGB(115, 177, 255));
    } else {
        RECT head{18, 8, client.right - 18, 32};
        g_marqueeNeeded = draw_marquee_text(mem, title, head, 15, RGB(248, 249, 252));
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
        draw_volume_control(mem, client.right);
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
        } else if (wp == kNoticeTimer) {
            if (g_noticeActive && GetTickCount64() >= g_noticeUntil) {
                g_noticeActive = false;
                KillTimer(hwnd, kNoticeTimer);
                begin_animation(false);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        } else if (wp == kPollTimer) {
            refresh_game_window();
            poll_media();
            bool visible = should_show_widget() || g_noticeActive || g_expanded || g_animating;
            if (!visible && !g_expanded) ShowWindow(hwnd, SW_HIDE);
            else {
                position_window();
                ShowWindow(hwnd, SW_SHOWNOACTIVATE);
            }
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (wp == kVizTimer) {
            if (g_marqueeNeeded || (g_playing && !g_expanded))
                InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_LBUTTONUP: {
        if (g_volumeDragging) {
            g_volumeDragging = false;
            ReleaseCapture();
            return 0;
        }
        if (g_animating) return 0;
        if (g_noticeActive) {
            g_noticeActive = false;
            KillTimer(hwnd, kNoticeTimer);
            begin_animation(false);
            return 0;
        }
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
    case WM_LBUTTONDOWN: {
        if (g_expanded && g_volumeAvailable && !g_noticeActive && !g_animating) {
            POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            if (p.y >= kVolumeTrackY - 13 && p.y <= kVolumeTrackY + 13 &&
                p.x >= kVolumeTrackLeft - 6 && p.x <= kVolumeTrackRight + 6) {
                g_volumeDragging = true;
                SetCapture(hwnd);
                update_volume_from_x(p.x);
                return 0;
            }
        }
        break;
    }
    case WM_MOUSEMOVE:
        if (g_volumeDragging) {
            update_volume_from_x(GET_X_LPARAM(lp));
            return 0;
        }
        break;
    case WM_CAPTURECHANGED:
        g_volumeDragging = false;
        return 0;
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_CLOSE: DestroyWindow(hwnd); return 0;
    case WM_DESTROY:
        KillTimer(hwnd, kPollTimer);
        KillTimer(hwnd, kAnimationTimer);
        if (g_animationTimerResolution) {
            timeEndPeriod(1);
            g_animationTimerResolution = false;
        }
        if (g_vizTimerResolution) {
            timeEndPeriod(1);
            g_vizTimerResolution = false;
        }
        KillTimer(hwnd, kVizTimer);
        KillTimer(hwnd, kNoticeTimer);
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
        SetTimer(g_window, kVizTimer, kVizMs, nullptr);
        log_event(L"Initial media poll starting");
        poll_media();
        log_event(L"Initial media poll finished");
        log_event(L"Initial window positioning starting");
        g_noticeActive = true;
        g_noticeUntil = GetTickCount64() + kNoticeDurationMs;
        begin_animation(true);
        SetTimer(g_window, kNoticeTimer, kNoticeCheckMs, nullptr);
        position_window();
        log_event(L"Initial window positioning finished");
        ShowWindow(g_window, SW_SHOWNOACTIVATE);
        log_event(L"Widget window initialized");
        MSG msg{};
        while (!g_stop.load() && GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (IsWindow(g_window)) DestroyWindow(g_window);
        g_window = nullptr;
    }
    if (g_musicVolumeControl) {
        g_musicVolumeControl->Release();
        g_musicVolumeControl = nullptr;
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
