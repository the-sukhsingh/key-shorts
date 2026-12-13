#include "notch.h"

#include "resource.h"
#include "theme.h"
#include "util.h"

#include <objidl.h>
#include <gdiplus.h>
#include <timeapi.h>
#include <shellapi.h>
#include <windowsx.h>
#include <shlwapi.h>
#include <shlobj.h>

#if defined(_MSC_VER)
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Media.Control.h>
#include <winrt/Windows.Storage.Streams.h>
#endif

#include <algorithm>
#include <map>
#include <cmath>
#include <cstring>
#include <vector>

namespace {

constexpr wchar_t kNotchClass[] = L"KeyShortsNotch";
constexpr UINT_PTR kAnimTimer = 1;
constexpr UINT_PTR kPollTimer = 2;
constexpr UINT kNotchRefresh = WM_APP + 10;
constexpr UINT kNotchInputDone = WM_APP + 12;
constexpr wchar_t kInputClass[] = L"KeyShortsNotchInput";

// Expanded panel, logical (96-DPI) units.
constexpr int kPanelW = 680;
constexpr int kPanelH = 384; // max surface height; per-screen heights vary
constexpr int kCollapsedH = 34; // compact pill height: room for 24px artwork + type

// Expanded screens (WinFloat-style modules).
enum ScreenId {
    SCR_HOME = 0,
    SCR_CLIP = 1,
    SCR_TIMER = 2,
    kScreenCount = 3,
};

enum ActionKind {
    A_None = 0,
    A_Tab,
    A_Play,
    A_Prev,
    A_Next,
    A_Progress,
    A_TimerChip,
    A_TimerPause,
    A_TimerCancel,
    A_TimerDismiss,
    A_ModeTab,
    A_SWToggle,
    A_SWReset,
    A_FocusToggle,
    A_FocusReset,
    A_AlarmAdd,
    A_AlarmToggle,
    A_AlarmDel,
    A_AlarmDismiss,
    A_AlarmSnooze,
    A_ClipCopy,
    A_ClipPin,
    A_ClipDel,
    A_ClipClear,
    A_OpenMain,
    A_ClipFilter,
    A_ClipSearch,
    A_ClipSearchClear,
    A_ClipAddText,
    A_ClipScrollTrack,
    A_ClipAddSave,
    A_ClipAddCancel,
    A_ClipAddField,
};

struct ActionRect {
    RECT rect{};
    int kind = A_None;
    int param = 0;
};

struct CountdownTimer {
    ULONGLONG deadline = 0;
    ULONGLONG remainingPaused = 0;
    ULONGLONG total = 0;
    int state = 0; // 0 idle, 1 running, 2 paused, 3 done
};

struct AlarmItem {
    int hour = 7;
    int minute = 0;
    bool enabled = true;
    ULONGLONG lastFiredKey = 0; // yyyymmdd of last fire
};



struct ClipItem {
    int kind = 0; // 0 text, 1 image file, 2 file path(s)
    std::wstring text; // text content, image path, or first file path
    std::wstring extra; // second line info
    bool pinned = false;
    ULONGLONG tick = 0;
};




enum class Hit {
    None,
    Body,
    PlayPause,
    Progress,
};

struct MusicState {
    bool hasSession = false;
    bool playing = false;
    std::wstring title;
    std::wstring artist;
    std::wstring app;
    std::int64_t basePosTicks = 0; // 100-ns ticks from song start at baseTick
    std::int64_t durationTicks = 0;
    ULONGLONG baseTick = 0;
    // Displayed playhead anchor: alpha-beta filtered toward polled
    // positions so the session's ~1s-quantized timeline updates don't make
    // the knob jump. posStuck marks sessions whose reported position is
    // frozen while playing (dispPos then free-runs at 1x).
    std::int64_t dispPosTicks = 0;
    std::int64_t dispDurationTicks = 0;
    ULONGLONG dispTick = 0;
    double dispVelTicksPerMs = 0; // filtered playback velocity (10000 = 1x)
    std::int64_t lastPolledPosTicks = -1;
    int stuckPolls = 0;
    int zeroPosPolls = 0;
    bool posStuck = false;
    Gdiplus::Bitmap* art = nullptr;
    std::vector<BYTE> artBytes;
    bool hasTint = false;
    COLORREF tintTop = RGB(0x05, 0x06, 0x0A);
    COLORREF tintBottom = RGB(0x05, 0x06, 0x0A);
    COLORREF tintMid = RGB(0x5B, 0x8D, 0xEF);
    COLORREF tintBright = RGB(0x7A, 0xA6, 0xF5);
};

struct Notch {
    HWND hwnd = nullptr;
    HWND appWindow = nullptr;
    RECT monitor{};
    bool monitorValid = false;
    HDC dibDC = nullptr;
    HBITMAP dib = nullptr;
    HGDIOBJ dibOld = nullptr;
    void* dibBits = nullptr;
    int dibW = 0;
    int dibH = 0;

    MusicState music;

    // Palette (dark defaults; light theme swaps these). Dark = pure black
    // island like the reference video: flat rows, hairlines, white pills.
    COLORREF cText = RGB(0xFF, 0xFF, 0xFF);
    COLORREF cSecondary = RGB(0xA8, 0xA8, 0xA8);
    COLORREF cMuted = RGB(0x76, 0x76, 0x76);
    COLORREF cRaised = RGB(0x14, 0x14, 0x14);
    COLORREF cRaisedHover = RGB(0x1F, 0x1F, 0x1F);
    COLORREF cHairline = RGB(0x26, 0x26, 0x26);
    COLORREF cPillTop = RGB(0x00, 0x00, 0x00);
    COLORREF cPillBottom = RGB(0x00, 0x00, 0x00);
    COLORREF cTipBg = RGB(0x1C, 0x1C, 0x1E);
    HFONT serif = nullptr;
    // Calm UI family (Calibri) used across the island.
    HFONT calmBody = nullptr;
    HFONT calmBodyBold = nullptr;
    HFONT calmMeta = nullptr;
    HFONT calmMetaBold = nullptr;
    int clipFilter = 0; // 0 all, 1 pinned, 2 text, 3 images, 4 files
    std::wstring clipSearch;
    ULONGLONG clipToastUntil = 0;
    int clipMaxScroll = 0;

    std::vector<CountdownTimer> timers;
    std::wstring lastShownSecond;

    // Stopwatch + Pomodoro focus.
    bool swRunning = false;
    ULONGLONG swStartTick = 0;
    ULONGLONG swPausedMs = 0;
    bool focusRunning = false;
    bool focusWork = true; // true work phase, false break phase
    ULONGLONG focusDeadline = 0;
    ULONGLONG focusPausedMs = 0;
    int focusSessions = 0;

    std::vector<AlarmItem> alarms;
    int ringingAlarm = -1; // index while firing
    ULONGLONG lastRingBeep = 0;

    std::vector<ClipItem> clips;

    bool userHidden = false;
    bool fsHidden = false;

    int timerMode = 0; // 0 countdowns, 1 stopwatch, 2 focus, 3 alarms

    int clipScroll = 0;
    int clipPreview = -1; // clips index shown in the clipboard viewer
    bool clipEditSearch = false; // inline editing in the search pill
    bool clipEditAdd = false;    // inline editing in the preview tile
    std::wstring clipEditText;
    std::wstring clipEditSaved;
    int clipEditCaret = 0;


    bool clipDrag = false; // dragging the clipboard strip scrollbar




    std::vector<ActionRect> actions;
    int hoverAction = -1;
    int pressAction = -1;

    int screen = SCR_HOME; // startup screen: narrow song home (not wide music)
    int transFrom = 0;
    ULONGLONG transStart = 0;
    bool transitioning = false;

    double posFrac = 0.5;
    bool pressActive = false;
    bool dragging = false;
    POINT dragStartCursor{};
    Hit pressHit = Hit::None;

    bool inside = false;
    POINT lastCursor{};
    ULONGLONG pinnedOutsideSince = 0;
    ULONGLONG lastInsideTick = 0;
    bool pinned = false;
    bool restCompact = true; // resting state: compact pill from startup (hover peeks, click pins)
    bool expanded = false; // animation target
    ULONGLONG dwellTick = 0;
    ULONGLONG leaveTick = 0;
    ULONGLONG peekUntil = 0;

    double curW = 0;
    double curH = 0;
    double toW = 0, toH = 0;
    // Expand/collapse is a velocity-preserving spring (not a fixed-duration
    // ease restarted per retarget): interrupting mid-flight reverses from
    // the current position AND velocity, so reversals never hitch.
    double velW = 0, velH = 0; // spring velocity, physical px/s
    double springOmega = 16.0, springZeta = 0.8;
    LONGLONG animLastQpc = 0;
    int presentW = 0, presentH = 0; // last presented pill size (rounded)
    int regionW = 0, regionH = 0;   // last SetWindowRgn pill size
    bool animating = false;

    Hit hoverHit = Hit::None;
    bool refreshing = false;
    ULONGLONG refreshStartedTick = 0;

    double eqCur[5] = {0.5, 0.5, 0.5, 0.5, 0.5};
    ULONGLONG eqLastTick = 0;

    RECT progressRect{};
    bool scrubbing = false;
    double scrubFrac = 0.0;
};

Notch g_notch;
bool g_suppressChrome = false; // true during the no-chrome panel render for glass blur

#if defined(_MSC_VER)
using SessionManager = winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionManager;
using Session = winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSession;
using PlaybackStatus = winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionPlaybackStatus;
Session g_session{nullptr};
SessionManager g_manager{nullptr};
#endif

int S(int value) {
    return theme::S(value);
}

// Forward declarations for the module services below.
RECT MonitorRect();
void SwitchScreen(int to);
void Expand(bool pin);
void StartTimerMinutes(int minutes);
void StartCustomTimerMs(ULONGLONG ms);

// ---------------------------------------------------------------------------
// Persistence (notch_data.txt beside config.ini)
std::wstring NotchDataPath() {
    return AppDataDir() + L"\\notch_data.txt";
}

void SaveNotchData() {
    std::wstring out;
    for (auto& a : g_notch.alarms) {
        out += L"alarm=" + std::to_wstring(a.hour) + L":" + std::to_wstring(a.minute) +
               L":" + (a.enabled ? L"1" : L"0") + L"\n";
    }
    for (auto& c : g_notch.clips) {
        out += L"clip=" + std::to_wstring(c.kind) + L":" + (c.pinned ? L"1" : L"0") + L"|" +
               EscapeValue(c.text) + L"|" + EscapeValue(c.extra) + L"\n";
    }
    EnsureDir(AppDataDir());
    WriteTextFileAtomic(NotchDataPath(), out);
}

void LoadNotchData() {
    std::wstring text;
    if (!ReadTextFile(NotchDataPath(), &text)) return;
    for (auto& line : SplitLines(text)) {
        if (line.rfind(L"alarm=", 0) == 0) {
            AlarmItem a;
            int h = 7, m = 0, en = 1;
            if (swscanf_s(line.c_str() + 6, L"%d:%d:%d", &h, &m, &en) >= 2) {
                a.hour = std::clamp(h, 0, 23);
                a.minute = std::clamp(m, 0, 59);
                a.enabled = en != 0;
                g_notch.alarms.push_back(a);
            }
        } else if (line.rfind(L"clip=", 0) == 0) {
            ClipItem c;
            int kind = 0, pin = 0;
            if (swscanf_s(line.c_str() + 5, L"%d:%d|", &kind, &pin) == 2) {
                size_t b1 = line.find(L'|', 5);
                size_t b2 = b1 == std::wstring::npos ? b1 : line.find(L'|', b1 + 1);
                c.kind = kind;
                c.pinned = pin != 0;
                if (b1 != std::wstring::npos) {
                    c.text = UnescapeValue(line.substr(b1 + 1, (b2 == std::wstring::npos ? line.size() : b2) - b1 - 1));
                }
                if (b2 != std::wstring::npos) c.extra = UnescapeValue(line.substr(b2 + 1));
                if (!c.text.empty()) g_notch.clips.push_back(std::move(c));
            }
        }
        // Any other lines from older data files are ignored.
    }
}

// ---------------------------------------------------------------------------







// --- Text input popup --------------------------------------------------------
enum InputKind {
    IN_ALARM = 0,
    IN_TIMER_CUSTOM = 1,
};

int g_inputKind = IN_ALARM;
std::wstring g_inputHint;
HWND g_inputHwnd = nullptr;
HWND g_inputEdit = nullptr;

std::wstring g_inputText;

LRESULT CALLBACK InputEditProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_KEYDOWN) {
        if (wParam == VK_RETURN) {
            if (g_inputHwnd) PostMessageW(g_inputHwnd, WM_COMMAND, 9001, 0);
            return 0;
        }
        if (wParam == VK_ESCAPE) {
            if (g_inputHwnd) DestroyWindow(g_inputHwnd);
            return 0;
        }
    }
    WNDPROC old = reinterpret_cast<WNDPROC>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    return CallWindowProcW(old, hwnd, message, wParam, lParam);
}

LRESULT CALLBACK InputProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_CREATE: {
        g_inputHwnd = hwnd;
        HWND edit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                                    S(12), S(30), S(396), S(24), hwnd, reinterpret_cast<HMENU>(9002),
                                    reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(hwnd, GWLP_HINSTANCE)), nullptr);
        g_inputEdit = edit;
        WNDPROC old = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(edit, GWLP_WNDPROC,
                                                                  reinterpret_cast<LONG_PTR>(InputEditProc)));
        SetWindowLongPtrW(edit, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(old));
        SendMessageW(edit, WM_SETFONT, reinterpret_cast<WPARAM>(g_notch.calmBody), TRUE);
        return 0;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        theme::FillSolid(dc, rc, RGB(0x12, 0x16, 0x22));
        theme::DrawLabel(dc, g_inputHint, RECT{S(12), S(4), rc.right - S(12), S(26)},
                         g_notch.calmMeta, g_notch.cSecondary);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_CTLCOLOREDIT: {
        HDC dc = reinterpret_cast<HDC>(wParam);
        SetBkColor(dc, RGB(0x12, 0x16, 0x22));
        SetTextColor(dc, g_notch.cText);
        static HBRUSH brush = nullptr;
        if (!brush) brush = CreateSolidBrush(RGB(0x12, 0x16, 0x22));
        return reinterpret_cast<LRESULT>(brush);
    }
    case WM_COMMAND:
        if (LOWORD(wParam) == 9001) {
            wchar_t buf[1024]{};
            GetWindowTextW(g_inputEdit, buf, 1024);
            g_inputText = buf;
            if (g_notch.hwnd) PostMessageW(g_notch.hwnd, kNotchInputDone, static_cast<WPARAM>(g_inputKind), 0);
            DestroyWindow(hwnd);
            return 0;
        }
        break;
    case WM_DESTROY:
        g_inputHwnd = nullptr;
        g_inputEdit = nullptr;
        break;
    default:
        break;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

void ShowNotchInput(int kind, const wchar_t* hint, const wchar_t* initial) {
    g_inputKind = kind;
    g_inputHint = hint;
    HINSTANCE inst = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(g_notch.hwnd, GWLP_HINSTANCE));
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = InputProc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kInputClass;
        RegisterClassExW(&wc);
        registered = true;
    }
    if (g_inputHwnd && IsWindow(g_inputHwnd)) DestroyWindow(g_inputHwnd);
    RECT notchRect{};
    GetWindowRect(g_notch.hwnd, &notchRect);
    RECT monitor = MonitorRect();
    int w = S(420);
    int h = S(62);
    int x = notchRect.left + (notchRect.right - notchRect.left) / 2 - w / 2;
    if (x < monitor.left) x = monitor.left;
    if (x + w > monitor.right) x = monitor.right - w;
    int y = notchRect.top + static_cast<int>(std::lround(g_notch.curH)) + S(6);
    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kInputClass, L"",
                                WS_POPUP | WS_BORDER, x, y, w, h, g_notch.hwnd, nullptr, inst, nullptr);
    if (!hwnd) return;
    ShowWindow(hwnd, SW_SHOW);
    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    if (initial && *initial) SetWindowTextW(g_inputEdit, initial);
    // The island is NOACTIVATE, so grabbing foreground needs the thread-input
    // attach trick or Windows silently refuses SetForegroundWindow.
    DWORD foregroundThread = 0;
    HWND foreground = GetForegroundWindow();
    if (foreground) foregroundThread = GetWindowThreadProcessId(foreground, nullptr);
    DWORD selfThread = GetCurrentThreadId();
    bool attached = false;
    if (foregroundThread && foregroundThread != selfThread) {
        attached = AttachThreadInput(selfThread, foregroundThread, TRUE) != FALSE;
    }
    SetForegroundWindow(hwnd);
    SetActiveWindow(hwnd);
    SetFocus(g_inputEdit);
    if (attached) AttachThreadInput(selfThread, foregroundThread, FALSE);
    BringWindowToTop(hwnd);
    SetFocus(g_inputEdit);
    if (initial && *initial) SendMessageW(g_inputEdit, EM_SETSEL, 0, -1);
}


// --- Inline clipboard editing: search pill / add field edited in place
// (no separate popup window). A scoped low-level keyboard hook captures
// keys while editing; the island is NOACTIVATE so it never takes focus.
HHOOK g_clipKeyHook = nullptr;

void EndClipEdit(bool commit) {
    if (!g_notch.clipEditSearch && !g_notch.clipEditAdd) return;
    if (commit) {
        if (g_notch.clipEditSearch) {
            g_notch.clipSearch = g_notch.clipEditText;
        } else if (g_notch.clipEditAdd) {
            std::wstring text = Trim(g_notch.clipEditText);
            if (!text.empty()) {
                ClipItem c;
                c.kind = 0;
                c.text = text;
                c.extra = L"Text";
                c.tick = GetTickCount64();
                g_notch.clips.insert(g_notch.clips.begin(), std::move(c));
                while (g_notch.clips.size() > 50) {
                    int rm = -1;
                    for (int i = static_cast<int>(g_notch.clips.size()) - 1; i >= 0; --i) {
                        if (!g_notch.clips[static_cast<size_t>(i)].pinned) { rm = i; break; }
                    }
                    if (rm < 0) break;
                    g_notch.clips.erase(g_notch.clips.begin() + rm);
                }
                SaveNotchData();
                g_notch.clipToastUntil = GetTickCount64() + 1800;
            }
        }
    } else if (g_notch.clipEditSearch) {
        g_notch.clipSearch = g_notch.clipEditSaved;
    }
    g_notch.clipEditSearch = false;
    g_notch.clipEditAdd = false;
    g_notch.clipEditText.clear();
    g_notch.clipEditSaved.clear();
    g_notch.clipEditCaret = 0;
    if (g_clipKeyHook) {
        UnhookWindowsHookEx(g_clipKeyHook);
        g_clipKeyHook = nullptr;
    }
    g_notch.clipScroll = 0;
    g_notch.clipPreview = -1;
    if (g_notch.hwnd) InvalidateRect(g_notch.hwnd, nullptr, FALSE);
}

LRESULT CALLBACK ClipKeyHookProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN)) {
        auto* k = reinterpret_cast<KBDLLHOOKSTRUCT*>(lParam);
        DWORD vk = k->vkCode;
        if (vk == VK_RETURN) {
            EndClipEdit(true);
            return 1;
        }
        if (vk == VK_ESCAPE) {
            EndClipEdit(false);
            return 1;
        }
        if (vk == VK_TAB) return 1;
        auto& ed = g_notch;
        if (vk == VK_BACK) {
            if (ed.clipEditCaret > 0) {
                ed.clipEditText.erase(static_cast<size_t>(ed.clipEditCaret) - 1, 1);
                --ed.clipEditCaret;
            }
        } else if (vk == VK_DELETE) {
            if (ed.clipEditCaret < static_cast<int>(ed.clipEditText.size())) {
                ed.clipEditText.erase(static_cast<size_t>(ed.clipEditCaret), 1);
            }
        } else if (vk == VK_LEFT) {
            if (ed.clipEditCaret > 0) --ed.clipEditCaret;
        } else if (vk == VK_RIGHT) {
            if (ed.clipEditCaret < static_cast<int>(ed.clipEditText.size())) ++ed.clipEditCaret;
        } else if (vk == VK_HOME) {
            ed.clipEditCaret = 0;
        } else if (vk == VK_END) {
            ed.clipEditCaret = static_cast<int>(ed.clipEditText.size());
        } else {
            BYTE kb[256]{};
            if (!GetKeyboardState(kb)) return CallNextHookEx(g_clipKeyHook, nCode, wParam, lParam);
            wchar_t buf[4]{};
            int n = ToUnicodeEx(static_cast<UINT>(vk), k->scanCode, kb, buf, 4, 0, GetKeyboardLayout(0));
            if (n <= 0) return CallNextHookEx(g_clipKeyHook, nCode, wParam, lParam);
            for (int i = 0; i < n; ++i) {
                if (buf[i] < L' ') continue;
                ed.clipEditText.insert(ed.clipEditText.begin() + ed.clipEditCaret, buf[i]);
                ++ed.clipEditCaret;
            }
        }
        if (ed.clipEditSearch) {
            ed.clipSearch = ed.clipEditText;
            ed.clipScroll = 0;
            ed.clipPreview = -1;
        }
        if (ed.hwnd) InvalidateRect(ed.hwnd, nullptr, FALSE);
        return 1;
    }
    return CallNextHookEx(g_clipKeyHook, nCode, wParam, lParam);
}

void BeginClipEditCommon() {
    if (g_clipKeyHook) {
        UnhookWindowsHookEx(g_clipKeyHook);
        g_clipKeyHook = nullptr;
    }
    g_clipKeyHook = SetWindowsHookExW(WH_KEYBOARD_LL, ClipKeyHookProc, GetModuleHandleW(nullptr), 0);
}

void StartClipSearchEdit() {
    EndClipEdit(true);
    g_notch.clipEditSearch = true;
    g_notch.clipEditAdd = false;
    g_notch.clipEditText = g_notch.clipSearch;
    g_notch.clipEditSaved = g_notch.clipSearch;
    g_notch.clipEditCaret = static_cast<int>(g_notch.clipEditText.size());
    BeginClipEditCommon();
    if (g_notch.hwnd) InvalidateRect(g_notch.hwnd, nullptr, FALSE);
}

void StartClipAddEdit() {
    EndClipEdit(true);
    g_notch.clipEditAdd = true;
    g_notch.clipEditSearch = false;
    g_notch.clipEditText.clear();
    g_notch.clipEditSaved.clear();
    g_notch.clipEditCaret = 0;
    BeginClipEditCommon();
    if (g_notch.hwnd) InvalidateRect(g_notch.hwnd, nullptr, FALSE);
}




RECT MonitorRect() {
    POINT pt{GetSystemMetrics(SM_CXSCREEN) / 2, 0};
    HMONITOR monitor = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (monitor && GetMonitorInfoW(monitor, &info)) return info.rcMonitor;
    return RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
}

std::wstring FormatClock(std::int64_t ticks100ns) {
    if (ticks100ns < 0) ticks100ns = 0;
    std::int64_t totalSeconds = ticks100ns / 10000000;
    std::int64_t hours = totalSeconds / 3600;
    std::int64_t minutes = (totalSeconds % 3600) / 60;
    std::int64_t seconds = totalSeconds % 60;
    wchar_t buf[32]{};
    if (hours > 0) {
        swprintf_s(buf, L"%lld:%02lld:%02lld", static_cast<long long>(hours),
                   static_cast<long long>(minutes), static_cast<long long>(seconds));
    } else {
        swprintf_s(buf, L"%lld:%02lld", static_cast<long long>(minutes),
                   static_cast<long long>(seconds));
    }
    return buf;
}



std::wstring FormatRemaining(ULONGLONG ms) {
    ULONGLONG totalSeconds = (ms + 999) / 1000;
    wchar_t buf[32]{};
    if (totalSeconds >= 3600) {
        swprintf_s(buf, L"%llu:%02llu:%02llu", static_cast<unsigned long long>(totalSeconds / 3600),
                   static_cast<unsigned long long>((totalSeconds % 3600) / 60),
                   static_cast<unsigned long long>(totalSeconds % 60));
    } else {
        swprintf_s(buf, L"%llu:%02llu", static_cast<unsigned long long>(totalSeconds / 60),
                   static_cast<unsigned long long>(totalSeconds % 60));
    }
    return buf;
}

ULONGLONG CountdownRemainingMs(const CountdownTimer& t) {
    if (t.state == 1) {
        ULONGLONG now = GetTickCount64();
        return t.deadline > now ? t.deadline - now : 0;
    }
    if (t.state == 2) return t.remainingPaused;
    return 0;
}

// Soonest active (running/paused) countdown; -1 if none.
int SoonestTimerIndex() {
    int best = -1;
    ULONGLONG bestMs = ULLONG_MAX;
    for (int i = 0; i < static_cast<int>(g_notch.timers.size()); ++i) {
        const CountdownTimer& t = g_notch.timers[static_cast<size_t>(i)];
        if (t.state != 1 && t.state != 2) continue;
        ULONGLONG ms = CountdownRemainingMs(t);
        if (ms < bestMs) {
            bestMs = ms;
            best = i;
        }
    }
    return best;
}

bool AnyTimerDone() {
    for (auto& t : g_notch.timers) if (t.state == 3) return true;
    return false;
}

ULONGLONG TimerRemainingMs() {
    int idx = SoonestTimerIndex();
    if (idx < 0) return 0;
    return CountdownRemainingMs(g_notch.timers[static_cast<size_t>(idx)]);
}

ULONGLONG StopwatchElapsedMs() {
    if (g_notch.swRunning) {
        return g_notch.swPausedMs + (GetTickCount64() - g_notch.swStartTick);
    }
    return g_notch.swPausedMs;
}

ULONGLONG FocusRemainingMs() {
    if (g_notch.focusRunning) {
        ULONGLONG now = GetTickCount64();
        return g_notch.focusDeadline > now ? g_notch.focusDeadline - now : 0;
    }
    return g_notch.focusPausedMs;
}

std::wstring ClockText() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t buf[32]{};
    swprintf_s(buf, L"%02d:%02d", st.wHour, st.wMinute);
    return buf;
}



HFONT MakeLocalFont(HWND hwnd, const wchar_t* face, int points, int weight) {
    UINT dpi = 96;
    if (hwnd) {
        UINT d = GetDpiForWindow(hwnd);
        if (d) dpi = d;
    }
    LOGFONTW lf{};
    lf.lfHeight = -MulDiv(points, static_cast<int>(dpi), 72);
    lf.lfWeight = weight;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = CLEARTYPE_QUALITY;
    lf.lfPitchAndFamily = DEFAULT_PITCH;
    wcsncpy_s(lf.lfFaceName, face, _TRUNCATE);
    return CreateFontIndirectW(&lf);
}

std::int64_t MusicPositionTicks() {
    const MusicState& music = g_notch.music;
    if (music.dispDurationTicks) {
        std::int64_t pos = music.dispPosTicks;
        if (music.dispTick && music.dispVelTicksPerMs > 0) {
            pos += static_cast<std::int64_t>(
                music.dispVelTicksPerMs *
                static_cast<double>(GetTickCount64() - music.dispTick));
        }
        if (pos < 0) pos = 0;
        if (pos > music.dispDurationTicks) pos = music.dispDurationTicks;
        return pos;
    }
    if (!music.durationTicks) return 0;
    std::int64_t pos = music.basePosTicks;
    if (music.playing && music.baseTick) {
        pos += static_cast<std::int64_t>((GetTickCount64() - music.baseTick) * 10000);
    }
    if (pos < 0) pos = 0;
    if (pos > music.durationTicks) pos = music.durationTicks;
    return pos;
}

int EqWidth() {
    return S(18);
}

COLORREF LerpColor(COLORREF a, COLORREF b, double t) {
    // NOTE: channel math must be signed -- unsigned subtraction wraps when
    // the target is darker and produced black bars.
    auto channel = [&](int from, int to) {
        return static_cast<int>(std::lround(from + (to - from) * t));
    };
    return RGB(channel(GetRValue(a), GetRValue(b)), channel(GetGValue(a), GetGValue(b)),
               channel(GetBValue(a), GetBValue(b)));
}

int RadiusFor(double wFloat, int h);
int TopRadiusFor(int w, int h);
HRGN ShapeRegion(int w, int h, int rTop, int rBottom, int dilate);
void PresentFrame(int w, int h);

Gdiplus::Color ToGdiColor(COLORREF color) {
    return Gdiplus::Color(255, static_cast<BYTE>(color & 0xFF),
                          static_cast<BYTE>((color >> 8) & 0xFF),
                          static_cast<BYTE>((color >> 16) & 0xFF));
}

void PositionNotch(double wFloat, double hFloat) {
    if (!g_notch.hwnd) return;
    RECT monitor = MonitorRect();
    g_notch.monitor = monitor;
    g_notch.monitorValid = true;
    int w = static_cast<int>(std::lround(wFloat));
    int h = static_cast<int>(std::lround(hFloat));
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    // Layered present: the compositor swaps in the newly rendered frame
    // atomically, so growing/shrinking never shows an unpainted flash.
    PresentFrame(w, h);
}

// Size morphing uses a damped spring (see BeginMotion / OnAnimTick), not a
// fixed-duration easing curve: retargets keep velocity, and the settle
// (~300ms) feels responsive without an overshoot bounce restarting at zero.

struct SizeWH {
    double w;
    double h;
};

struct CompactInfo {
    int kind = 9; // 1 timer done, 2 alarm, 3 music playing, 4 timer,
                  // 5 focus, 6 stopwatch, 7 music paused, 9 idle, 10 copied toast
    std::wstring text;
    bool eq = false;
    bool dot = false;
    bool tick = false; // drawn checkmark icon (clipboard toast)
    COLORREF dotColor = RGB(0x5B, 0x8D, 0xEF);
};

CompactInfo GetCompactInfo(bool ignoreToast = false) {
    CompactInfo info;
    if (!ignoreToast && GetTickCount64() < g_notch.clipToastUntil) {
        info.kind = 10;
        info.tick = true;
        info.dotColor = RGB(0x35, 0xD4, 0x61);
        info.text = L"Copied";
        return info;
    }
    if (g_notch.ringingAlarm >= 0) {
        info.kind = 2;
        info.dot = true;
        info.dotColor = theme::kDanger;
        info.text = L"Alarm!";
        return info;
    }
    if (AnyTimerDone()) {
        info.kind = 1;
        info.dot = true;
        info.dotColor = theme::kAccent;
        info.text = L"Done!";
        return info;
    }
    bool musicShown = g_notch.music.hasSession && !g_notch.music.title.empty();
    if (musicShown && g_notch.music.playing) {
        info.kind = 3;
        info.eq = true;
        info.text = g_notch.music.title;
        return info;
    }
    int soonest = SoonestTimerIndex();
    if (soonest >= 0) {
        info.kind = 4;
        info.dot = true;
        info.dotColor = g_notch.timers[static_cast<size_t>(soonest)].state == 1
                            ? theme::kAccent
                            : g_notch.cMuted;
        info.text = FormatRemaining(TimerRemainingMs());
        return info;
    }
    if (g_notch.focusRunning) {
        info.kind = 5;
        info.dot = true;
        info.dotColor = RGB(0x4C, 0xC3, 0x8A);
        info.text = (g_notch.focusWork ? L"Focus " : L"Break ") +
                    FormatRemaining(FocusRemainingMs());
        return info;
    }
    if (g_notch.swRunning) {
        info.kind = 6;
        info.dot = true;
        info.dotColor = theme::kAccent;
        info.text = FormatRemaining(StopwatchElapsedMs());
        return info;
    }
    if (musicShown) {
        info.kind = 7;
        info.text = g_notch.music.title;
        return info;
    }
    info.kind = 9;
    info.dot = true;
    info.dotColor = theme::kAccent;
    info.text = ClockText();
    return info;
}

SizeWH CollapsedSize() {
    HDC dc = GetDC(g_notch.hwnd);
    auto measure = [&](const std::wstring& text, HFONT font) {
        HGDIOBJ old = SelectObject(dc, font);
        SIZE size{};
        GetTextExtentPoint32W(dc, text.c_str(), static_cast<int>(text.size()), &size);
        SelectObject(dc, old);
        return size.cx;
    };
    // Size from the underlying info, never the toast: "Copied" appearing
    // must not resize (jitter) the collapsed pill. Measured with the exact
    // font DrawCollapsed draws each kind in (idle kind 9 uses the serif,
    // which used to be measured in calmMeta and then ellipsized on screen).
    CompactInfo info = GetCompactInfo(true);
    HFONT textFont = g_notch.calmMetaBold;
    if (!info.eq && info.kind != 4) {
        textFont = (info.kind == 9 && g_notch.serif) ? g_notch.serif : g_notch.calmMeta;
    }
    int textW = measure(info.text, textFont);
    // Layout must mirror DrawCollapsed exactly: artwork sits concentrically
    // in the pill's rounded left end (pad = (pillH - art) / 2, 5 at current
    // sizes) + 12 gap, 12 gap before the EQ, 16 right pad; dot slot is 16
    // wide. +6 slack absorbs GDI vs GDI+ measurement differences so titles
    // don't ellipsize a hair before the cap.
    int width;
    if (info.eq) {
        int artPad = (S(kCollapsedH) - S(24)) / 2;
        width = artPad + S(24) + S(12) + std::min(textW, S(215)) + S(6) + S(12) + EqWidth() + S(16);
    } else if (info.dot) {
        width = S(16) + S(16) + textW + S(6) + S(16);
    } else {
        width = S(16) + textW + S(6) + S(16);
    }
    ReleaseDC(g_notch.hwnd, dc);
    int minW = S(132);
    int maxW = S(445);
    if (width < minW) width = minW;
    if (width > maxW) width = maxW;
    return {static_cast<double>(width), static_cast<double>(S(kCollapsedH))};
}

double ExpandedWidth();

int RadiusFor(double wFloat, int h) {
    double expandedW = ExpandedWidth();
    double collapsedW = CollapsedSize().w;
    double f = 0;
    if (expandedW > collapsedW) {
        f = (wFloat - collapsedW) / (expandedW - collapsedW);
        if (f < 0) f = 0;
        if (f > 1) f = 1;
    }
    int collapsedR = h / 2;
    int expandedR = S(28);
    return static_cast<int>(std::lround(collapsedR + (expandedR - collapsedR) * f));
}

int TopRadiusFor(int w, int /*h*/) {
    // Top flare amount: how far past the pill sides the top edge extends
    // along the screen edge before sweeping inward.
    return std::min(S(24), std::max(1, w / 6));
}

// Flush-top pill shape with flared top corners: the black extends past
// the pill sides along the screen edge, then sweeps inward (concave) to
// the vertical sides; deep radius at the bottom. Origin (ox, oy) lets the
// same path build a slightly dilated region for clipping/hit-testing.
// rTop is the flare amount beyond each side.
void AddNotchPath(Gdiplus::GraphicsPath& path, int ox, int oy, int w, int h, int rTop,
                  int rBottom) {
    int rb = std::max(0, std::min(rBottom, std::min(w, h)));
    if (rb > w / 2) rb = w / 2;
    int flare = std::max(0, rTop);
    int fy = std::min(S(26), std::max(0, h - rb));
    if (fy <= 0) flare = 0;
    path.StartFigure();
    if (flare > 0) {
        path.AddLine(ox - flare, oy, ox + w + flare, oy);
        path.AddBezier(Gdiplus::PointF(static_cast<Gdiplus::REAL>(ox + w + flare),
                                       static_cast<Gdiplus::REAL>(oy)),
                       Gdiplus::PointF(static_cast<Gdiplus::REAL>(ox + w + flare * 0.25f),
                                       static_cast<Gdiplus::REAL>(oy)),
                       Gdiplus::PointF(static_cast<Gdiplus::REAL>(ox + w),
                                       static_cast<Gdiplus::REAL>(oy + fy * 0.45f)),
                       Gdiplus::PointF(static_cast<Gdiplus::REAL>(ox + w),
                                       static_cast<Gdiplus::REAL>(oy + fy)));
    } else {
        path.AddLine(ox, oy, ox + w, oy);
    }
    path.AddLine(ox + w, oy + fy, ox + w, oy + h - rb);
    if (rb > 0) {
        path.AddArc(ox + w - 2 * rb, oy + h - 2 * rb, 2 * rb, 2 * rb, 0, 90);
        path.AddLine(ox + w - rb, oy + h, ox + rb, oy + h);
        path.AddArc(ox, oy + h - 2 * rb, 2 * rb, 2 * rb, 90, 90);
    } else {
        path.AddLine(ox + w, oy + h, ox, oy + h);
    }
    path.AddLine(ox, oy + h - rb, ox, oy + fy);
    if (flare > 0) {
        path.AddBezier(Gdiplus::PointF(static_cast<Gdiplus::REAL>(ox),
                                       static_cast<Gdiplus::REAL>(oy + fy)),
                       Gdiplus::PointF(static_cast<Gdiplus::REAL>(ox),
                                       static_cast<Gdiplus::REAL>(oy + fy * 0.45f)),
                       Gdiplus::PointF(static_cast<Gdiplus::REAL>(ox - flare * 0.25f),
                                       static_cast<Gdiplus::REAL>(oy)),
                       Gdiplus::PointF(static_cast<Gdiplus::REAL>(ox - flare),
                                       static_cast<Gdiplus::REAL>(oy)));
    }
    path.CloseFigure();
}

HRGN ShapeRegion(int w, int h, int rTop, int rBottom, int dilate) {
    Gdiplus::GraphicsPath path;
    AddNotchPath(path, -dilate, -dilate, w + dilate * 2, h + dilate * 2, rTop + dilate,
                 rBottom + dilate);
    Gdiplus::Region region(&path);
    HDC dc = CreateCompatibleDC(nullptr);
    if (!dc) return nullptr;
    Gdiplus::Graphics g(dc);
    HRGN hrgn = region.GetHRGN(&g);
    DeleteDC(dc);
    return hrgn;
}

int ScreenHeightLogical(int scr) {
    switch (scr) {
    case SCR_HOME: return 196;
    case SCR_TIMER: return 336;
    case SCR_CLIP: return 384;
    default: return kPanelH;
    }
}

double ExpandedWidth() {
    // Home is the narrow music panel; Clipboard and Timer use full width.
    if (g_notch.screen == SCR_HOME) return static_cast<double>(S(460));
    return static_cast<double>(S(kPanelW));
}

SizeWH ExpandedSize() {
    int h = ScreenHeightLogical(g_notch.screen);
    return {ExpandedWidth(), static_cast<double>(S(h))};
}

SizeWH TargetSize() {
    if (g_notch.expanded) return ExpandedSize();
    return CollapsedSize();
}

LONGLONG AnimNowQpc() {
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

// Aim the size spring at a new target. Velocity is deliberately NOT reset:
// when the target flips mid-flight (expand -> collapse, screen switch),
// the spring reverses from its current motion instead of restarting an
// ease from zero, which is what made reversals hitch/jitter.
void BeginMotion(SizeWH target) {
    g_notch.toW = target.w;
    g_notch.toH = target.h;
    // Expand: a touch softer with a whisper of overshoot (Dynamic Island
    // feel). Collapse: snappier, less bounce — exits should be quicker
    // than entrances so the island feels responsive, not trailing.
    if (g_notch.expanded) {
        g_notch.springOmega = 15.0;
        g_notch.springZeta = 0.78;
    } else {
        g_notch.springOmega = 18.0;
        g_notch.springZeta = 0.84;
    }
    if (!g_notch.animating) g_notch.animLastQpc = AnimNowQpc();
    g_notch.animating = true;
}

void StartAnimation(SizeWH target) {
    BeginMotion(target);
}

void Expand(bool pin) {
    if (pin) g_notch.pinned = true;
    if (g_notch.expanded) return;
    g_notch.expanded = true;
    StartAnimation(TargetSize());
}

void Collapse() {
    g_notch.pinned = false;
    if (!g_notch.expanded) return;
    g_notch.expanded = false;
    StartAnimation(TargetSize());
}

void RetargetToTarget() {
    SizeWH target = TargetSize();
    // Mid-flight retargets just move the spring target (velocity kept), so
    // a screen switch during a morph veers smoothly to the new size
    // instead of finishing the old morph first and then starting another.
    if (g_notch.animating) {
        BeginMotion(target);
        return;
    }
    if (std::abs(target.w - g_notch.curW) > 1.0 || std::abs(target.h - g_notch.curH) > 1.0) {
        BeginMotion(target);
    }
}

void RetargetCollapsed() {
    if (g_notch.expanded) return;
    RetargetToTarget();
}

void DrawTransportGlyph(HDC dc, const RECT& rect, int kind, COLORREF color) {
    // kind: 0 prev, 1 play, 2 pause, 3 next
    Gdiplus::Graphics g(dc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    Gdiplus::SolidBrush brush(Gdiplus::Color(255, GetRValue(color), GetGValue(color), GetBValue(color)));
    int cx = (rect.left + rect.right) / 2;
    int cy = (rect.top + rect.bottom) / 2;
    int halfH = S(7);
    if (kind == 2) {
        int barW = S(3);
        int gap = S(3);
        g.FillRectangle(&brush, cx - gap - barW, cy - halfH, barW, halfH * 2);
        g.FillRectangle(&brush, cx + gap, cy - halfH, barW, halfH * 2);
        return;
    }
    int barW = S(3);
    if (kind == 1) {
        Gdiplus::Point pts[3] = {Gdiplus::Point(cx - S(5), cy - halfH), Gdiplus::Point(cx - S(5), cy + halfH),
                                 Gdiplus::Point(cx + S(7), cy)};
        g.FillPolygon(&brush, pts, 3);
        return;
    }
    int left = kind == 0 ? cx - S(8) : cx - S(8);
    int right = kind == 0 ? cx + S(8) : cx + S(8);
    if (kind == 0) {
        g.FillRectangle(&brush, left, cy - halfH, barW, halfH * 2);
        Gdiplus::Point pts[3] = {Gdiplus::Point(right, cy - halfH), Gdiplus::Point(right, cy + halfH),
                                 Gdiplus::Point(left + barW + S(1), cy)};
        g.FillPolygon(&brush, pts, 3);
    } else {
        g.FillRectangle(&brush, right - barW, cy - halfH, barW, halfH * 2);
        Gdiplus::Point pts[3] = {Gdiplus::Point(left, cy - halfH), Gdiplus::Point(left, cy + halfH),
                                 Gdiplus::Point(right - barW - S(1), cy)};
        g.FillPolygon(&brush, pts, 3);
    }
}

COLORREF ScaleColor(COLORREF color, double factor);

void DrawEqGlow(HDC dc, int x, int cy, bool playing) {
    if (!g_notch.music.hasTint) return;
    int cx = x + EqWidth() / 2;
    int rx = S(26);
    int ry = S(17);
    Gdiplus::Graphics g(dc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    Gdiplus::GraphicsPath ellipse;
    ellipse.AddEllipse(cx - rx, cy - ry, rx * 2, ry * 2);
    Gdiplus::PathGradientBrush glowBrush(&ellipse);
    COLORREF tint = g_notch.music.tintMid;
    Gdiplus::Color center(static_cast<BYTE>(playing ? 55 : 12),
                          static_cast<BYTE>(tint & 0xFF), static_cast<BYTE>((tint >> 8) & 0xFF),
                          static_cast<BYTE>((tint >> 16) & 0xFF));
    Gdiplus::Color surround(0, 0, 0, 0);
    int count = 1;
    glowBrush.SetCenterColor(center);
    glowBrush.SetSurroundColors(&surround, &count);
    g.FillPath(&glowBrush, &ellipse);
}

void DrawEqBars(HDC dc, int x, int cy, bool playing) {
    constexpr int kBars = 5;
    // Frozen waveform shown while paused: calm, clearly still, unlike the
    // tiny ascending stubs that made it look broken.
    constexpr double kFrozen[kBars] = {0.34, 0.72, 0.44, 0.88, 0.55};
    int barW = S(2);
    int gap = S(2);
    int maxH = S(13);
    int minH = S(3);
    double t = static_cast<double>(GetTickCount64()) / 1000.0;

    COLORREF gradientStart = g_notch.music.hasTint ? g_notch.music.tintBright : RGB(0xC7, 0xDB, 0xFE);
    COLORREF gradientEnd =
        g_notch.music.hasTint ? g_notch.music.tintMid : theme::kAccentPressed;

    // Ease displayed heights toward their targets with a dt-corrected
    // exponential step: dropped/coalesced timer frames then glide instead
    // of jumping between sampled sine values.
    ULONGLONG nowTick = GetTickCount64();
    double dt = g_notch.eqLastTick ? static_cast<double>(nowTick - g_notch.eqLastTick) / 1000.0
                                   : 0.016;
    g_notch.eqLastTick = nowTick;
    if (dt > 0.1) dt = 0.1;
    double step = 1.0 - std::exp(-dt * 14.0);

    for (int i = 0; i < kBars; ++i) {
        double v;
        if (playing) {
            double bounce = std::sin(t * (4.2 + i * 0.85) + i * 1.7);
            double shimmer = std::sin(t * 7.0 + i * 2.3);
            v = 0.55 + 0.26 * bounce + 0.12 * shimmer;
            if (v < 0.22) v = 0.22;
            if (v > 1.0) v = 1.0;
            v = std::pow(v, 1.25);
        } else {
            v = kFrozen[i];
        }
        g_notch.eqCur[i] += (v - g_notch.eqCur[i]) * step;
        v = g_notch.eqCur[i];
        int hgt = minH + static_cast<int>(v * static_cast<double>(maxH - minH));
        int bx = x + i * (barW + gap);
        int by = cy - hgt / 2;

        RECT bar{bx, by, bx + barW, by + hgt};
        COLORREF color = LerpColor(gradientStart, gradientEnd,
                                   static_cast<double>(i) / static_cast<double>(kBars - 1));
        if (!playing) {
            color = ScaleColor(LerpColor(color, RGB(0x35, 0x3B, 0x46), 0.72), 0.85);
        }
        theme::FillRound(dc, bar, barW / 2, color);
    }
}

// GDI+ grayscale-AA text: GDI ClearType corrupts glyphs on the transparent
// layered surface (black cores, color ghosts), GDI+ composites correctly.
void DrawNotchLabel(HDC dc, const std::wstring& textIn, const RECT& rect, HFONT hfont,
                    COLORREF color, int align) {
    // Strip astral-plane emoji (surrogate pairs + variation selectors):
    // Segoe UI has no glyphs for them and they render as tofu boxes.
    std::wstring text;
    text.reserve(textIn.size());
    for (size_t i = 0; i < textIn.size();) {
        wchar_t c = textIn[i];
        if (c >= 0xD800 && c <= 0xDBFF) {
            i += (i + 1 < textIn.size() && textIn[i + 1] >= 0xDC00 && textIn[i + 1] <= 0xDFFF) ? 2 : 1;
            continue;
        }
        if (c >= 0xDC00 && c <= 0xDFFF) { ++i; continue; }
        if (c == 0xFE0F) { ++i; continue; }
        text += c;
        ++i;
    }
    LOGFONTW lf{};
    GetObjectW(hfont, sizeof(lf), &lf);
    Gdiplus::FontFamily family(lf.lfFaceName);
    INT style = lf.lfWeight >= FW_SEMIBOLD ? Gdiplus::FontStyleBold : Gdiplus::FontStyleRegular;
    Gdiplus::Font font(&family, static_cast<Gdiplus::REAL>(std::abs(lf.lfHeight)), style,
                       Gdiplus::UnitPixel);

    Gdiplus::Graphics g(dc);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);
    Gdiplus::SolidBrush brush(ToGdiColor(color));
    Gdiplus::StringFormat format;
    format.SetAlignment(align == 1 ? Gdiplus::StringAlignmentCenter
                                   : align == 2 ? Gdiplus::StringAlignmentFar
                                                : Gdiplus::StringAlignmentNear);
    format.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    format.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    format.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
    Gdiplus::RectF layout(static_cast<Gdiplus::REAL>(rect.left),
                          static_cast<Gdiplus::REAL>(rect.top),
                          static_cast<Gdiplus::REAL>(rect.right - rect.left),
                          static_cast<Gdiplus::REAL>(rect.bottom - rect.top));
    g.DrawString(text.c_str(), -1, &font, layout, &format, &brush);
}

void DrawArt(HDC dc, const RECT& rect);

void DrawCollapsed(HDC dc, int width, int height) {
    // Items centered: artwork, text, EQ, dot/badge all share the pill's
    // vertical center.
    int cy = height / 2;
    int x = S(16);
    CompactInfo info = GetCompactInfo();
    if (info.eq) {
        int art = S(24);
        // Concentric with the pill's rounded left end (end-cap radius
        // height/2, center at (height/2, cy)): the artwork's circle then
        // follows the pill's roundness with a uniform inset all around
        // (5 logical at current sizes, same as its top/bottom margin)
        // instead of sitting 16px in with uneven gaps along the curve.
        int artX = std::max(0, (height - art) / 2);
        RECT thumb{artX, cy - art / 2, artX + art, cy - art / 2 + art};
        DrawArt(dc, thumb);
        x = artX + art + S(12);
        int eqX = width - S(16) - EqWidth();
        DrawEqGlow(dc, eqX, cy, true);
        DrawEqBars(dc, eqX, cy, true);
        DrawNotchLabel(dc, info.text, RECT{x, 0, eqX - S(12), height},
                       g_notch.calmMetaBold, g_notch.cText, 0);
        return;
    }
    if (info.tick) {
        // Badge tick: filled green circle with a white check drawn inside.
        int r = S(10);
        int bcx = x + r;
        theme::FillEllipse(dc, RECT{bcx - r, cy - r, bcx + r, cy + r}, info.dotColor);
        Gdiplus::Graphics g(dc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        Gdiplus::Pen pen(ToGdiColor(RGB(255, 255, 255)),
                         static_cast<Gdiplus::REAL>(std::max(2, S(2))));
        pen.SetStartCap(Gdiplus::LineCapRound);
        pen.SetEndCap(Gdiplus::LineCapRound);
        pen.SetLineJoin(Gdiplus::LineJoinRound);
        Gdiplus::PointF p1(static_cast<Gdiplus::REAL>(bcx - S(4)), static_cast<Gdiplus::REAL>(cy + S(1)));
        Gdiplus::PointF p2(static_cast<Gdiplus::REAL>(bcx - S(1)), static_cast<Gdiplus::REAL>(cy + S(4)));
        Gdiplus::PointF p3(static_cast<Gdiplus::REAL>(bcx + S(5)), static_cast<Gdiplus::REAL>(cy - S(4)));
        g.DrawLine(&pen, p1, p2);
        g.DrawLine(&pen, p2, p3);
        x += S(20) + S(10);
    } else if (info.dot) {
        int dotR = S(3);
        theme::FillEllipse(dc, RECT{x, cy - dotR, x + dotR * 2, cy + dotR}, info.dotColor);
        x += S(16);
    }
    HFONT font = info.kind == 4 ? g_notch.calmMetaBold
                                : (info.kind == 9 && g_notch.serif ? g_notch.serif : g_notch.calmMeta);
    COLORREF color = info.kind == 0 || info.kind == 1 || info.kind == 2
                         ? info.dotColor
                         : g_notch.cText;
    if (info.kind == 9) color = g_notch.cSecondary;
    DrawNotchLabel(dc, info.text, RECT{x, 0, width - S(16), height}, font, color, 0);
}


// ---------------------------------------------------------------------------
// Action registration: painters register clickable rects; HitTest walks this
// list in reverse so small buttons drawn over rows win.
int RegAction(const RECT& rect, int kind, int param = 0) {
    if (rect.right <= rect.left || rect.bottom <= rect.top) return -1;
    ActionRect a;
    a.rect = rect;
    a.kind = kind;
    a.param = param;
    g_notch.actions.push_back(a);
    return static_cast<int>(g_notch.actions.size()) - 1;
}

bool ActionHot(int kind, int param = -1) {
    int idx = g_notch.hoverAction;
    if (idx < 0 || idx >= static_cast<int>(g_notch.actions.size())) return false;
    const ActionRect& a = g_notch.actions[static_cast<size_t>(idx)];
    return a.kind == kind && (param < 0 || a.param == param);
}

RECT PressShrink(const RECT& source, int myIndex) {
    if (myIndex < 0 || g_notch.pressAction != myIndex || !g_notch.pressActive) return source;
    int cx = (source.left + source.right) / 2;
    int cy = (source.top + source.bottom) / 2;
    int w = static_cast<int>((source.right - source.left) * 0.98);
    int h = static_cast<int>((source.bottom - source.top) * 0.98);
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    return RECT{cx - w / 2, cy - h / 2, cx - w / 2 + w, cy - h / 2 + h};
}

constexpr COLORREF kBlue = RGB(0x2F, 0x7B, 0xF2);
constexpr COLORREF kGreen = RGB(0x35, 0xD4, 0x61);

// style: 0 raised dark pill, 1 white pill (primary), 2 ghost-danger, 3 blue pill
void Btn(HDC dc, const RECT& rect, const std::wstring& text, int kind, int param, int style) {
    int idx = RegAction(rect, kind, param);
    RECT r = PressShrink(rect, idx);
    bool hot = ActionHot(kind, param);
    COLORREF bg;
    if (style == 1) bg = hot ? RGB(0xE6, 0xE6, 0xE6) : RGB(0xFF, 0xFF, 0xFF);
    else if (style == 3) bg = hot ? RGB(0x4A, 0x90, 0xFF) : kBlue;
    else if (style == 2) bg = hot ? RGB(0x3A, 0x1E, 0x24) : g_notch.cRaised;
    else bg = hot ? g_notch.cRaisedHover : g_notch.cRaised;
    int rad = std::min(S(14), static_cast<int>((r.bottom - r.top) / 2));
    theme::FillRound(dc, r, rad, bg);
    COLORREF fg;
    if (style == 1) fg = RGB(0x08, 0x0A, 0x12);
    else if (style == 3) fg = RGB(0xFF, 0xFF, 0xFF);
    else if (style == 2 && hot) fg = RGB(0xFF, 0x9A, 0xA8);
    else fg = hot ? g_notch.cText : g_notch.cSecondary;
    HFONT font = (style == 1 || style == 3) ? g_notch.calmBodyBold : g_notch.calmBody;
    DrawNotchLabel(dc, text, r, font, fg, 1);
}


void DrawTextLines(HDC dc, const std::wstring& text, const RECT& rect, HFONT font, COLORREF color,
                   int lineHeight, bool centered = false) {
    // Word-wrap into lines that fit, draw centered vertically-ish from top.
    // Measure with GDI+ using the same font DrawNotchLabel draws with: GDI's
    // GetTextExtentPoint32W reports narrower runs for the serif face, which
    // let a line through the wrap test only to have it ellipsized on screen.
    LOGFONTW lf{};
    GetObjectW(font, sizeof(lf), &lf);
    Gdiplus::FontFamily family(lf.lfFaceName);
    INT style = lf.lfWeight >= FW_SEMIBOLD ? Gdiplus::FontStyleBold : Gdiplus::FontStyleRegular;
    Gdiplus::Font measureFont(&family, static_cast<Gdiplus::REAL>(std::abs(lf.lfHeight)), style,
                              Gdiplus::UnitPixel);
    Gdiplus::Graphics measureG(dc);
    measureG.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);
    Gdiplus::StringFormat measureFmt;
    measureFmt.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    auto textWidth = [&](const std::wstring& s) {
        Gdiplus::RectF box;
        measureG.MeasureString(s.c_str(), -1, &measureFont, Gdiplus::PointF(0.0f, 0.0f),
                               &measureFmt, &box);
        return static_cast<int>(std::ceil(box.Width));
    };
    int avail = rect.right - rect.left;
    std::vector<std::wstring> lines;
    std::wstring cur;
    size_t start = 0;
    auto flushWord = [&](std::wstring word) {
        std::wstring trial = cur.empty() ? word : cur + L" " + word;
        if (textWidth(trial) > avail && !cur.empty()) {
            lines.push_back(cur);
            cur = word;
        } else {
            cur = trial;
        }
    };
    while (start <= text.size()) {
        size_t nl = text.find(L'\n', start);
        std::wstring para = text.substr(start, nl == std::wstring::npos ? std::wstring::npos : nl - start);
        size_t ps = 0;
        while (ps <= para.size()) {
            size_t sp = para.find(L' ', ps);
            std::wstring word = para.substr(ps, sp == std::wstring::npos ? std::wstring::npos : sp - ps);
            if (!word.empty()) flushWord(word);
            if (sp == std::wstring::npos) break;
            ps = sp + 1;
        }
        if (nl == std::wstring::npos) break;
        if (!cur.empty()) { lines.push_back(cur); cur.clear(); }
        start = nl + 1;
    }
    if (!cur.empty()) lines.push_back(cur);
    // Manual centering: measure each line and offset its draw rect so the
    // glyphs land on the exact center (GDI+ center alignment drifts).
    int maxLines = lineHeight > 0 ? (rect.bottom - rect.top) / lineHeight : 0;
    int visible = std::min(static_cast<int>(lines.size()), maxLines);
    int y = rect.top;
    if (centered) {
        int totalH = visible * lineHeight;
        int availH = rect.bottom - rect.top;
        if (totalH < availH) y = rect.top + (availH - totalH) / 2;
    }
    for (int li = 0; li < visible; ++li) {
        std::wstring line = lines[static_cast<size_t>(li)];
        // Last visible line with more behind it gets an ellipsis so clipped
        // titles read as "more text" instead of a silently cut sentence.
        if (li + 1 == visible && static_cast<int>(lines.size()) > visible) line += L"\x2026";
        bool manual = false;
        int lw = 0;
        if (centered) {
            lw = textWidth(line);
            manual = lw <= rect.right - rect.left;
        }
        if (manual) {
            int lx = rect.left + ((rect.right - rect.left) - lw) / 2;
            DrawNotchLabel(dc, line, RECT{lx, y, lx + lw + S(16), y + lineHeight}, font, color, 0);
        } else {
            DrawNotchLabel(dc, line, RECT{rect.left, y, rect.right, y + lineHeight}, font, color,
                           centered ? 1 : 0);
        }
        y += lineHeight;
    }
}


COLORREF ScaleColor(COLORREF color, double factor);

void AddRoundPath(Gdiplus::GraphicsPath& path, const RECT& r, int radius) {
    int w = r.right - r.left;
    int h = r.bottom - r.top;
    if (w <= 0 || h <= 0) return;
    int d = std::min(radius * 2, std::min(w, h));
    if (d <= 0) {
        path.AddRectangle(Gdiplus::Rect(r.left, r.top, w, h));
        return;
    }
    path.AddArc(r.left, r.top, d, d, 180, 90);
    path.AddArc(r.right - d, r.top, d, d, 270, 90);
    path.AddArc(r.right - d, r.bottom - d, d, d, 0, 90);
    path.AddArc(r.left, r.bottom - d, d, d, 90, 90);
    path.CloseFigure();
}

void ComputeTintForArt() {
    MusicState& music = g_notch.music;
    music.hasTint = false;
    if (!music.art) return;

    UINT width = music.art->GetWidth();
    UINT height = music.art->GetHeight();
    if (!width || !height) return;

    long long sumR = 0, sumG = 0, sumB = 0, count = 0;
    long long vibR = 0, vibG = 0, vibB = 0, vibCount = 0;
    int stepX = std::max(1, static_cast<int>(width) / 56);
    int stepY = std::max(1, static_cast<int>(height) / 56);
    for (UINT y = 0; y < height; y += static_cast<UINT>(stepY)) {
        for (UINT x = 0; x < width; x += static_cast<UINT>(stepX)) {
            Gdiplus::Color pixel;
            if (music.art->GetPixel(x, y, &pixel) != Gdiplus::Ok) continue;
            int r = pixel.GetR();
            int g = pixel.GetG();
            int b = pixel.GetB();
            sumR += r;
            sumG += g;
            sumB += b;
            ++count;
            int mx = std::max(r, std::max(g, b));
            int mn = std::min(r, std::min(g, b));
            if (mx - mn >= 36) {
                vibR += r;
                vibG += g;
                vibB += b;
                ++vibCount;
            }
        }
    }
    if (!count) return;

    COLORREF avg = RGB(static_cast<int>(sumR / count), static_cast<int>(sumG / count),
                       static_cast<int>(sumB / count));
    COLORREF vib = vibCount >= count / 20 && vibCount > 0
                       ? RGB(static_cast<int>(vibR / vibCount), static_cast<int>(vibG / vibCount),
                             static_cast<int>(vibB / vibCount))
                       : avg;

    COLORREF dark = ScaleColor(LerpColor(avg, vib, 0.55), 0.34);
    double lum = 0.2126 * GetRValue(dark) + 0.7152 * GetGValue(dark) + 0.0722 * GetBValue(dark);
    if (lum > 72.0 && lum > 0.0) dark = ScaleColor(dark, 72.0 / lum);

    COLORREF mid = LerpColor(vib, RGB(255, 255, 255), 0.22);
    int mx = std::max(GetRValue(mid), std::max(GetGValue(mid), GetBValue(mid)));
    if (mx > 0 && mx < 165) mid = ScaleColor(mid, 165.0 / static_cast<double>(mx));

    music.tintTop = dark;
    music.tintBottom = ScaleColor(LerpColor(vib, avg, 0.4), 0.14);
    music.tintMid = mid;
    music.tintBright = LerpColor(mid, RGB(255, 255, 255), 0.4);
    music.hasTint = true;
}

COLORREF ScaleColor(COLORREF color, double factor) {
    auto channel = [&](COLORREF value) {
        int scaled = static_cast<int>(value * factor);
        return static_cast<BYTE>(scaled > 255 ? 255 : scaled);
    };
    return RGB(channel(GetRValue(color)), channel(GetGValue(color)), channel(GetBValue(color)));
}

// Antialiased rounded-rect clip for images/cards. Replaces the old
// CreateRoundRectRgn clips: GDI regions have binary edges, so artwork and
// card corners stair-stepped visibly. Draw through `guard.g` while the
// guard is alive; the DC state (incl. the panel clip) is restored after.
struct RoundedClipGuard {
    HDC dc;
    int saved;
    Gdiplus::Graphics g;
    RoundedClipGuard(HDC dc_, const RECT& r, int radius) : dc(dc_), saved(SaveDC(dc_)), g(dc_) {
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        int w = r.right - r.left, h = r.bottom - r.top;
        int d = std::min(radius * 2, std::min(w, h));
        Gdiplus::GraphicsPath path;
        if (d <= 0) {
            path.AddRectangle(Gdiplus::Rect(r.left, r.top, w, h));
        } else {
            path.AddArc(r.left, r.top, d, d, 180, 90);
            path.AddArc(r.right - d, r.top, d, d, 270, 90);
            path.AddArc(r.right - d, r.bottom - d, d, d, 0, 90);
            path.AddArc(r.left, r.bottom - d, d, d, 90, 90);
            path.CloseFigure();
        }
        g.SetClip(&path);
    }
    ~RoundedClipGuard() { RestoreDC(dc, saved); }
    RoundedClipGuard(const RoundedClipGuard&) = delete;
    RoundedClipGuard& operator=(const RoundedClipGuard&) = delete;
};

void DrawArt(HDC dc, const RECT& rect) {
    // Corner radius scales with the thumb: full-size art keeps a 12px
    // squircle, while the small compact thumb (<=30 logical) is fully
    // rounded into a circle.
    int artSide = std::min(rect.right - rect.left, rect.bottom - rect.top);
    int artRad = artSide <= S(30)
                     ? std::max(1, artSide / 2)
                     : std::max(1, std::min(S(12), artSide * 3 / 10));
    if (g_notch.music.art) {
        {
        RoundedClipGuard guard(dc, rect, artRad);
        Gdiplus::Graphics& g = guard.g;
        g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        UINT aw = g_notch.music.art->GetWidth();
        UINT ah = g_notch.music.art->GetHeight();
        if (aw && ah) {
            int side = static_cast<int>(std::min(aw, ah));
            int sx = static_cast<int>((aw - side) / 2);
            int sy = static_cast<int>((ah - side) / 2);
            Gdiplus::Rect dest(rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top);
            g.DrawImage(g_notch.music.art, dest, sx, sy, side, side, Gdiplus::UnitPixel);
        }
        } // RoundedClipGuard restores the DC clip here
        theme::StrokeRound(dc, rect, artRad, g_notch.cHairline);
        return;
    }
    theme::FillRound(dc, rect, artRad, g_notch.cRaised);
    if (g_notch.music.playing) {
        DrawEqBars(dc, rect.left + (rect.right - rect.left) / 2 - EqWidth() / 2,
                   (rect.top + rect.bottom) / 2, true);
    } else {
        DrawNotchLabel(dc, L"\xE8D6", rect, theme::Font().icon, g_notch.cMuted, 1);
    }
}

// ---------------------------------------------------------------------------
// Video-style design language: pure-black island, serif display type, mini
// nav cluster + battery/gear chrome, scenic gradient cards, flat rows.
Gdiplus::Color AlphaColor(COLORREF color, BYTE alpha) {
    return Gdiplus::Color(alpha, static_cast<BYTE>(color & 0xFF),
                          static_cast<BYTE>((color >> 8) & 0xFF),
                          static_cast<BYTE>((color >> 16) & 0xFF));
}



HFONT SerifFont() { return g_notch.serif; }


// Dot-matrix digits (3x5) for timers, like the reference focus card.
void DrawDotMatrix(HDC dc, const std::wstring& text, int cx, int y, int pitch, COLORREF color) {
    static const char* kDigits[10][5] = {
        {"111", "101", "101", "101", "111"}, {"010", "110", "010", "010", "111"},
        {"111", "001", "111", "100", "111"}, {"111", "001", "011", "001", "111"},
        {"101", "101", "111", "001", "001"}, {"111", "100", "111", "001", "111"},
        {"111", "100", "111", "101", "111"}, {"111", "001", "010", "010", "010"},
        {"111", "101", "111", "101", "111"}, {"111", "101", "111", "001", "111"}};
    int charW = pitch * 4;
    int totalW = static_cast<int>(text.size()) * charW - pitch;
    int x = cx - totalW / 2;
    int r = std::max(1, static_cast<int>(pitch * 0.42f));
    for (wchar_t ch : text) {
        if (ch >= L'0' && ch <= L'9') {
            const char* const* pat = kDigits[ch - L'0'];
            for (int row = 0; row < 5; ++row) {
                for (int col = 0; col < 3; ++col) {
                    if (pat[row][col] != '1') continue;
                    int dx = x + col * pitch;
                    int dy = y + row * pitch;
                    theme::FillEllipse(dc, RECT{dx - r, dy - r, dx + r, dy + r}, color);
                }
            }
        } else if (ch == L':') {
            theme::FillEllipse(dc, RECT{x - r, y + pitch - r, x + r, y + pitch + r}, color);
            theme::FillEllipse(dc, RECT{x - r, y + pitch * 3 - r, x + r, y + pitch * 3 + r}, color);
        }
        x += charW;
    }
}

// Scenic gradient card: vertical gradient, grip pill, optional grass strip.
void ScenicCard(HDC dc, const RECT& r, COLORREF top, COLORREF bottom, bool grass) {
    RoundedClipGuard guard(dc, r, S(16));
    {
        Gdiplus::Graphics& g = guard.g;
        Gdiplus::LinearGradientBrush brush(Gdiplus::PointF(0.0f, static_cast<Gdiplus::REAL>(r.top)),
                                           Gdiplus::PointF(0.0f, static_cast<Gdiplus::REAL>(r.bottom)),
                                           ToGdiColor(top), ToGdiColor(bottom));
        g.FillRectangle(&brush, Gdiplus::Rect(r.left, r.top, r.right - r.left, r.bottom - r.top));
        // soft distant band
        Gdiplus::SolidBrush band(AlphaColor(RGB(255, 255, 255), 22));
        g.FillEllipse(&band, r.left - S(40), r.top + S(38), (r.right - r.left) + S(120), S(34));
    }
    if (grass) {
        int gy = r.bottom - S(8);
        for (int x = r.left - S(4); x < r.right; x += S(5)) {
            int hgt = S(6) + static_cast<int>((std::abs((x * 37) % 11)) % 8);
            COLORREF gc = ((x / S(5)) % 2 == 0) ? RGB(0x5E, 0xC8, 0x3A) : RGB(0x8F, 0xDC, 0x4E);
            theme::FillRound(dc, RECT{x, gy - hgt + S(6), x + S(6), r.bottom}, S(3), gc);
        }
    }
    // grip pill (well inside the card, still under the guard's clip)
    int gw = S(26);
    RECT grip{(r.left + r.right) / 2 - gw / 2, r.top + S(5), (r.left + r.right) / 2 + gw / 2, r.top + S(10)};
    theme::FillRound(dc, grip, S(3), RGB(0xE8, 0xEE, 0xF2));
}




// Cluster icons: filled pictograms in a dark pill (reference style).
// Active = white fill, inactive = gray fill; details knocked out dark.
void DrawNavIcon(HDC dc, const RECT& r, int screen, bool active, bool onGlass = false) {
    int cx = (r.left + r.right) / 2;
    int cy = (r.top + r.bottom) / 2;
    // Glyphs were drawn for a 22-logical button; scale them with the actual
    // button height, then shrink by 0.86: the buttons/pill keep their full
    // size, only the glyphs inside are smaller (more breathing room).
    double fit = (static_cast<double>(r.bottom - r.top) /
                  static_cast<double>(std::max(1, S(22)))) * 0.86;
    auto SS = [&](int v) {
        return static_cast<int>(std::lround(theme::S((v * 4) / 5) * fit));
    };
    auto FS = [&](int v) {
        return static_cast<int>(std::lround(theme::S(v) * fit));
    };
    // On the frosted pill the glyphs flip dark-on-light for contrast.
    COLORREF ink = onGlass ? (active ? RGB(0xF5, 0xF5, 0xF5) : RGB(0xB5, 0xB5, 0xB5))
                           : (active ? RGB(0xF5, 0xF5, 0xF5) : RGB(0x99, 0x99, 0x99));
    COLORREF knock = onGlass ? RGB(0x33, 0x33, 0x38) : RGB(0x16, 0x16, 0x16);
    Gdiplus::Graphics g(dc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    auto pt = [](int x, int y) {
        return Gdiplus::PointF(static_cast<Gdiplus::REAL>(x), static_cast<Gdiplus::REAL>(y));
    };
    if (screen == SCR_HOME) {
        Gdiplus::GraphicsPath house;
        house.StartFigure();
        house.AddLine(pt(cx - SS(11), cy + SS(1)), pt(cx, cy - SS(10)));
        house.AddLine(pt(cx, cy - SS(10)), pt(cx + SS(11), cy + SS(1)));
        house.AddLine(pt(cx + SS(11), cy + SS(1)), pt(cx + SS(8), cy + SS(1)));
        house.AddLine(pt(cx + SS(8), cy + SS(1)), pt(cx + SS(8), cy + SS(10)));
        house.AddLine(pt(cx + SS(8), cy + SS(10)), pt(cx - SS(8), cy + SS(10)));
        house.AddLine(pt(cx - SS(8), cy + SS(10)), pt(cx - SS(8), cy + SS(1)));
        house.CloseFigure();
        Gdiplus::SolidBrush brush(ToGdiColor(ink));
        g.FillPath(&brush, &house);
        theme::FillRound(dc, RECT{cx - SS(3), cy + SS(4), cx + SS(3), cy + SS(10)}, SS(1), knock);
        return;
    }
    if (screen == SCR_CLIP) {
        theme::FillRound(dc, RECT{cx - SS(9), cy - SS(10), cx + SS(9), cy - SS(10) + SS(20)}, SS(3), ink);
        theme::FillRound(dc, RECT{cx - SS(4), cy - SS(13), cx + SS(4), cy - SS(8)}, SS(2), knock);
        theme::FillRound(dc, RECT{cx - SS(5), cy - SS(4), cx + SS(5), cy - SS(2)}, SS(1), knock);
        theme::FillRound(dc, RECT{cx - SS(5), cy + SS(1), cx + SS(3), cy + SS(3)}, SS(1), knock);
        theme::FillRound(dc, RECT{cx - SS(5), cy + SS(6), cx + SS(5), cy + SS(8)}, SS(1), knock);
        return;
    }
    if (screen == SCR_TIMER) {
        int rad = SS(10);
        theme::FillEllipse(dc, RECT{cx - rad, cy - rad, cx + rad, cy + rad}, ink);
        Gdiplus::Pen handPen(ToGdiColor(knock),
                             static_cast<Gdiplus::REAL>(std::max(1.2f, static_cast<float>(SS(2)) * 0.85f)));
        handPen.SetStartCap(Gdiplus::LineCapRound);
        handPen.SetEndCap(Gdiplus::LineCapRound);
        g.DrawLine(&handPen, pt(cx, cy), pt(cx, cy - SS(6)));
        g.DrawLine(&handPen, pt(cx, cy), pt(cx + SS(5), cy + SS(3)));
        int dr = std::max(1, SS(2));
        theme::FillEllipse(dc, RECT{cx - dr, cy - dr, cx + dr, cy + dr}, knock);
        return;
    }
}



void DrawChrome(HDC dc, int width) {
    if (!g_notch.expanded) return;
    (void)width;
    int pad = S(18);
    // Top-left nav cluster: Home (music), Clipboard, Timer.
    struct ClusterBtn { int screen; };
    static const ClusterBtn kCluster[3] = {
        {SCR_HOME},
        {SCR_CLIP},
        {SCR_TIMER},
    };
    int btnW = S(22), btnH = S(22), gap = S(5);
    int clusterW = btnW * 3 + gap * 2 + S(4);
    RECT cluster{pad, S(3), pad + clusterW, S(3) + btnH + S(4)};
    // Frosted pill: no border/highlight - PresentFrame blends this fill
    // toward translucent white and DWM blurs the backdrop behind it.
    theme::FillRound(dc, cluster, (cluster.bottom - cluster.top) / 2, RGB(0x2E, 0x2E, 0x33));
    for (int i = 0; i < 3; ++i) {
        int bx = cluster.left + S(2) + i * (btnW + gap);
        RECT btn{bx, cluster.top + S(2), bx + btnW, cluster.bottom - S(2)};
        bool active = g_notch.screen == kCluster[i].screen;
        bool hot = ActionHot(A_Tab, kCluster[i].screen);
        if (hot && !active) {
            theme::FillRound(dc, btn, S(9), RGB(0x26, 0x26, 0x26));
        }
        DrawNavIcon(dc, btn, kCluster[i].screen, active);
        RegAction(btn, A_Tab, kCluster[i].screen);
    }
}


void PaintHome(HDC dc, int width, int height) {
    (void)height;
    int pad = S(18);
    // Song home: the music panel.
    bool shown = g_notch.music.hasSession && !g_notch.music.title.empty();
    COLORREF tintMid = g_notch.music.hasTint ? g_notch.music.tintMid : theme::kAccent;
    RECT art{pad, S(46), pad + S(48), S(46) + S(48)};
    DrawArt(dc, art);
    int textX = art.right + S(14);
    int titleRight = width - pad;
    if (shown && g_notch.music.playing) {
        titleRight = width - pad - EqWidth() - S(12);
        DrawEqBars(dc, width - pad - EqWidth(), S(62), true);
    }
    DrawNotchLabel(dc, shown ? g_notch.music.title : L"No music playing",
                   RECT{textX, S(48), titleRight, S(72)}, SerifFont(),
                   shown ? g_notch.cText : g_notch.cSecondary, 0);
    std::wstring artist = shown ? g_notch.music.artist : L"Play a song in Spotify or your browser";
    if (shown && !g_notch.music.app.empty() && !artist.empty()) artist += L" \xB7 " + g_notch.music.app;
    DrawNotchLabel(dc, artist, RECT{textX, S(74), width - pad, S(94)}, g_notch.calmMeta,
                   g_notch.cSecondary, 0);

    std::int64_t pos = MusicPositionTicks();
    std::int64_t dur = g_notch.music.durationTicks;
    double frac = dur > 0 ? static_cast<double>(pos) / static_cast<double>(dur) : 0.0;
    if (frac < 0) frac = 0;
    if (frac > 1) frac = 1;
    double drawFrac = g_notch.scrubbing ? g_notch.scrubFrac : frac;
    std::int64_t drawPos = g_notch.scrubbing
                               ? static_cast<std::int64_t>(g_notch.scrubFrac * static_cast<double>(dur))
                               : pos;
    int progY = S(112);
    RECT elapsedR{pad, progY - S(3), pad + S(64), progY + S(13)};
    RECT durR{width - pad - S(64), progY - S(3), width - pad, progY + S(13)};
    RECT progress{pad + S(68), progY + S(3), width - pad - S(68), progY + S(7)};
    g_notch.progressRect = progress;
    theme::FillRound(dc, progress, S(2), RGB(0x2C, 0x2C, 0x2C));
    RegAction(progress, A_Progress, 0);
    if (drawFrac > 0.0) {
        RECT filled = progress;
        filled.right = progress.left + static_cast<int>((progress.right - progress.left) * drawFrac);
        if (filled.right > filled.left) {
            theme::FillRound(dc, filled, S(2), tintMid);
        }
    }
    DrawNotchLabel(dc, FormatClock(drawPos), elapsedR, g_notch.calmMeta, tintMid, 0);
    DrawNotchLabel(dc, FormatClock(dur), durR, g_notch.calmMeta, tintMid, 2);

    // Grouped transport cluster: list . prev . play . next.
    int playSize = S(38), sideSize = S(30), iconSize = S(26);
    int gapA = S(12), gapB = S(20);
    int totalW = iconSize + gapA + sideSize + gapB + playSize + gapB + sideSize;
    int gx = (width - totalW) / 2;
    int cyBase = S(132);
    RECT listR{gx, cyBase + S(6), gx + iconSize, cyBase + S(6) + iconSize};
    RECT prevR{listR.right + gapA, cyBase + S(4), listR.right + gapA + sideSize, cyBase + S(4) + sideSize};
    RECT playR{prevR.right + gapB, cyBase, prevR.right + gapB + playSize, cyBase + playSize};
    RECT nextR{playR.right + gapB, cyBase + S(4), playR.right + gapB + sideSize, cyBase + S(4) + sideSize};
    DrawNotchLabel(dc, L"\x2630", listR, g_notch.calmBody, g_notch.cSecondary, 1);
    RegAction(listR, A_OpenMain, 0);
    {
        int i1 = RegAction(prevR, A_Prev, 0);
        DrawTransportGlyph(dc, PressShrink(prevR, i1), 0, shown ? g_notch.cText : g_notch.cMuted);
        int i2 = RegAction(playR, A_Play, 0);
        DrawTransportGlyph(dc, PressShrink(playR, i2), g_notch.music.playing ? 2 : 1,
                           shown ? g_notch.cText : g_notch.cMuted);
        int i3 = RegAction(nextR, A_Next, 0);
        DrawTransportGlyph(dc, PressShrink(nextR, i3), 3, shown ? g_notch.cText : g_notch.cMuted);
    }
}




void PaintTimer(HDC dc, int width, int height) {
    int pad = S(18);
    int bottom = height - S(12);
    COLORREF tintMid = g_notch.music.hasTint ? g_notch.music.tintMid : kBlue;
    // Segmented modes.
    {
        const wchar_t* labels[4] = {L"Countdown", L"Stopwatch", L"Focus", L"Alarms"};
        RECT segR{pad, S(48), width - pad, S(48) + S(30)};
        theme::FillRound(dc, segR, S(15), RGB(0x1C, 0x1C, 0x1E));
        int segW = (segR.right - segR.left - S(4)) / 4;
        for (int i = 0; i < 4; ++i) {
            RECT seg{segR.left + S(2) + i * segW, segR.top + S(2), segR.left + S(2) + (i + 1) * segW,
                     segR.bottom - S(2)};
            bool on = g_notch.timerMode == i;
            if (on) theme::FillRound(dc, seg, S(13), RGB(0xFF, 0xFF, 0xFF));
            DrawNotchLabel(dc, labels[i], seg, on ? g_notch.calmBodyBold : g_notch.calmBody,
                           on ? RGB(0x08, 0x08, 0x08) : g_notch.cSecondary, 1);
            RegAction(seg, A_ModeTab, i);
        }
    }
    if (g_notch.timerMode == 1 || g_notch.timerMode == 2) {
        bool focus = g_notch.timerMode == 2;
        RECT card{pad, S(92), width - pad, bottom};
        ScenicCard(dc, card, focus ? RGB(0x6D, 0x3B, 0xD8) : RGB(0x1E, 0x6F, 0xE8),
                   focus ? RGB(0x9B, 0x5C, 0xFF) : RGB(0x3B, 0x8C, 0xFF), true);
        if (!focus) {
            ULONGLONG elapsed = StopwatchElapsedMs();
            std::wstring big = FormatRemaining(elapsed);
            if (big.size() > 5) big = big.substr(big.size() - 5);
            DrawDotMatrix(dc, big, (card.left + card.right) / 2, card.top + S(36), S(10), RGB(255, 255, 255));
            DrawNotchLabel(dc, g_notch.swRunning ? L"Running" : L"Ready",
                           RECT{card.left, card.top + S(96), card.right, card.top + S(118)},
                           g_notch.calmMeta, RGB(235, 242, 255), 1);
            int bw = S(140), bh = S(34), gap = S(10);
            int total = bw * 2 + gap;
            int x0 = (width - total) / 2;
            Btn(dc, RECT{x0, card.bottom - S(52), x0 + bw, card.bottom - S(52) + bh},
                g_notch.swRunning ? L"Pause" : L"Start", A_SWToggle, 0, 1);
            Btn(dc, RECT{x0 + bw + gap, card.bottom - S(52), x0 + bw + gap + bw, card.bottom - S(52) + bh},
                L"Reset", A_SWReset, 0, 0);
        } else {
            ULONGLONG rem = FocusRemainingMs();
            ULONGLONG totalMs = g_notch.focusWork ? 25ULL * 60 * 1000 : 5ULL * 60 * 1000;
            if (g_notch.focusPausedMs) totalMs = g_notch.focusPausedMs;
            if (rem == 0) rem = totalMs;
            std::wstring big = FormatRemaining(rem);
            if (big.size() > 5) big = big.substr(big.size() - 5);
            DrawDotMatrix(dc, big, (card.left + card.right) / 2, card.top + S(30), S(10), RGB(255, 255, 255));
            RECT track{card.left + S(70), card.top + S(92), card.right - S(70), card.top + S(96)};
            double fr = totalMs ? 1.0 - static_cast<double>(rem) / static_cast<double>(totalMs) : 0;
            if (fr < 0) fr = 0;
            if (fr > 1) fr = 1;
            theme::FillRound(dc, track, S(2), RGB(0xB9, 0x9D, 0xFF));
            RECT filled = track;
            filled.right = track.left + static_cast<int>((track.right - track.left) * fr);
            if (filled.right > filled.left) theme::FillRound(dc, filled, S(2), RGB(255, 255, 255));
            DrawNotchLabel(dc, std::wstring(g_notch.focusWork ? L"Focus" : L"Break") + L" · " +
                                   std::to_wstring(g_notch.focusSessions) + L" session(s) done",
                           RECT{card.left, card.top + S(102), card.right, card.top + S(122)},
                           g_notch.calmMeta, RGB(240, 235, 255), 1);
            int bw = S(140), bh = S(34), gap = S(10);
            int total = bw * 2 + gap;
            int x0 = (width - total) / 2;
            Btn(dc, RECT{x0, card.bottom - S(52), x0 + bw, card.bottom - S(52) + bh},
                g_notch.focusRunning ? L"Pause" : L"Start", A_FocusToggle, 0, 1);
            Btn(dc, RECT{x0 + bw + gap, card.bottom - S(52), x0 + bw + gap + bw, card.bottom - S(52) + bh},
                L"Reset", A_FocusReset, 0, 0);
        }
        return;
    }
    if (g_notch.timerMode == 3) {
        int y = S(92);
        if (g_notch.ringingAlarm >= 0) {
            RECT banner{pad, y, width - pad, y + S(48)};
            theme::FillRound(dc, banner, S(12), kBlue);
            AlarmItem& ra = g_notch.alarms[static_cast<size_t>(g_notch.ringingAlarm)];
            wchar_t buf[64]{};
            swprintf_s(buf, L"Alarm %02d:%02d", ra.hour, ra.minute);
            DrawNotchLabel(dc, buf, RECT{banner.left + S(14), banner.top, banner.left + S(200), banner.bottom},
                           g_notch.calmBodyBold, RGB(255, 255, 255), 0);
            Btn(dc, RECT{banner.right - S(210), banner.top + S(9), banner.right - S(146), banner.bottom - S(9)},
                L"Snooze 5m", A_AlarmSnooze, 0, 0);
            Btn(dc, RECT{banner.right - S(138), banner.top + S(9), banner.right - S(14), banner.bottom - S(9)},
                L"Dismiss", A_AlarmDismiss, 0, 1);
            y += S(58);
        }
        DrawNotchLabel(dc, L"Alarms", RECT{pad, y, pad + S(160), y + S(28)}, SerifFont(), g_notch.cText, 0);
        Btn(dc, RECT{width - pad - S(140), y - S(2), width - pad, y - S(2) + S(28)}, L"+ Alarm", A_AlarmAdd, 0, 1);
        y += S(36);
        if (g_notch.alarms.empty()) {
            DrawNotchLabel(dc, L"No alarms yet.", RECT{pad, y + S(20), width - pad, y + S(48)},
                           g_notch.calmMeta, g_notch.cMuted, 1);
        }
        for (int i = 0; i < static_cast<int>(g_notch.alarms.size()) && y + S(40) <= bottom; ++i) {
            AlarmItem& a = g_notch.alarms[static_cast<size_t>(i)];
            RECT row{pad, y, width - pad, y + S(40)};
            if (ActionHot(A_AlarmToggle, i)) theme::FillRound(dc, row, S(10), RGB(0x14, 0x14, 0x14));
            wchar_t buf[32]{};
            swprintf_s(buf, L"%02d:%02d", a.hour, a.minute);
            DrawNotchLabel(dc, buf, RECT{row.left + S(12), row.top, row.left + S(110), row.bottom},
                           SerifFont(), a.enabled ? g_notch.cText : g_notch.cMuted, 0);
            DrawNotchLabel(dc, a.enabled ? L"Daily" : L"Off",
                           RECT{row.left + S(122), row.top, row.right - S(170), row.bottom},
                           g_notch.calmMeta, g_notch.cMuted, 0);
            RegAction(row, A_AlarmToggle, i);
            Btn(dc, RECT{row.right - S(120), row.top + S(7), row.right - S(52), row.bottom - S(7)},
                a.enabled ? L"On" : L"Off", A_AlarmToggle, i, a.enabled ? 1 : 0);
            Btn(dc, RECT{row.right - S(44), row.top + S(7), row.right - S(12), row.bottom - S(7)},
                L"×", A_AlarmDel, i, 2);
            y += S(40) + S(4);
        }
        return;
    }
    // Countdowns
    const wchar_t* labels[6] = {L"1m", L"5m", L"10m", L"15m", L"30m", L"Custom…"};
    int gap = S(8);
    int chipW = (width - pad * 2 - gap * 5) / 6;
    for (int i = 0; i < 6; ++i) {
        int x = pad + i * (chipW + gap);
        RECT chip{x, S(92), x + chipW, S(92) + S(30)};
        Btn(dc, chip, labels[i], i < 5 ? A_TimerChip : A_AlarmAdd, i, 0);
    }
    int y = S(134);
    if (g_notch.timers.empty()) {
        DrawNotchLabel(dc, L"Start a timer, then get back to work.",
                       RECT{pad, y + S(26), width - pad, y + S(52)}, g_notch.calmMeta, g_notch.cMuted, 1);
        return;
    }
    for (int i = 0; i < static_cast<int>(g_notch.timers.size()); ++i) {
        if (y + S(54) > bottom) break;
        CountdownTimer& t = g_notch.timers[static_cast<size_t>(i)];
        RECT row{pad, y, width - pad, y + S(54)};
        if (ActionHot(A_TimerPause, i) || ActionHot(A_TimerCancel, i)) {
            theme::FillRound(dc, row, S(12), RGB(0x10, 0x10, 0x10));
        }
        ULONGLONG rem = CountdownRemainingMs(t);
        std::wstring big = t.state == 3 ? L"Time's up!" : FormatRemaining(rem);
        DrawNotchLabel(dc, big, RECT{row.left + S(12), row.top + S(4), row.left + S(220), row.top + S(30)},
                       g_notch.calmMetaBold, t.state == 3 ? kBlue : g_notch.cText, 0);
        std::wstring stateText = t.state == 1 ? L"Running" : t.state == 2 ? L"Paused" : t.state == 3 ? L"Done" : L"";
        if (!stateText.empty()) {
            DrawNotchLabel(dc, stateText + L" · " + FormatClock(static_cast<std::int64_t>(t.total) * 10000),
                           RECT{row.left + S(12), row.top + S(32), row.left + S(220), row.bottom - S(4)},
                           g_notch.calmMeta, g_notch.cMuted, 0);
        }
        RECT track{row.left + S(12), row.bottom - S(9), row.right - S(170), row.bottom - S(5)};
        double fr = t.total ? 1.0 - static_cast<double>(rem) / static_cast<double>(t.total) : 0;
        if (fr < 0) fr = 0;
        if (fr > 1) fr = 1;
        theme::FillRound(dc, track, S(2), RGB(0x2C, 0x2C, 0x2C));
        RECT filled = track;
        filled.right = track.left + static_cast<int>((track.right - track.left) * fr);
        if (filled.right > filled.left) theme::FillRound(dc, filled, S(2), tintMid);
        if (t.state == 3) {
            Btn(dc, RECT{row.right - S(140), row.top + S(13), row.right - S(14), row.bottom - S(13)},
                L"Dismiss", A_TimerDismiss, i, 1);
        } else {
            Btn(dc, RECT{row.right - S(150), row.top + S(13), row.right - S(78), row.bottom - S(13)},
                t.state == 1 ? L"Pause" : L"Resume", A_TimerPause, i, 1);
            Btn(dc, RECT{row.right - S(70), row.top + S(13), row.right - S(14), row.bottom - S(13)},
                L"Cancel", A_TimerCancel, i, 0);
        }
        y += S(54) + S(6);
    }
}

void PaintClipboard(HDC dc, int width, int height) {
    const int pad = S(18);
    const int bottom = height - S(14);

    // Filtered indices first: the header reports how many clips are visible.
    std::vector<int> idxs;
    for (int i = 0; i < static_cast<int>(g_notch.clips.size()); ++i) {
        ClipItem& c = g_notch.clips[static_cast<size_t>(i)];
        bool ok = true;
        if (g_notch.clipFilter == 1 && !c.pinned) ok = false;
        if (g_notch.clipFilter == 2 && c.kind != 0) ok = false;
        if (g_notch.clipFilter == 3 && c.kind != 1) ok = false;
        if (g_notch.clipFilter == 4 && c.kind != 2) ok = false;
        if (ok && !g_notch.clipSearch.empty()) {
            std::wstring hay = Lower(c.text + c.extra);
            if (hay.find(Lower(g_notch.clipSearch)) == std::wstring::npos) ok = false;
        }
        if (ok) idxs.push_back(i);
    }

    auto measure = [&](const std::wstring& s, HFONT f) {
        return static_cast<int>(theme::MeasureText(dc, s, f).cx);
    };

    // ---- Header: serif title, quiet count chip, search pill ----------------
    const int headTop = S(44);
    const int headH = S(30);
    const std::wstring headTitle = L"Clipboard";
    int headTitleW = measure(headTitle, SerifFont());
    DrawNotchLabel(dc, headTitle, RECT{pad, headTop, pad + headTitleW + S(20), headTop + headH},
                   SerifFont(), g_notch.cText, 0);

    bool filtered = g_notch.clipFilter != 0 || !g_notch.clipSearch.empty();
    std::wstring countText =
        filtered ? std::to_wstring(idxs.size()) + L" of " +
                       std::to_wstring(g_notch.clips.size())
                 : std::to_wstring(g_notch.clips.size()) +
                       (g_notch.clips.size() == 1 ? L" clip" : L" clips");
    {
        int chipH = S(20);
        int chipW = measure(countText, g_notch.calmMetaBold) + S(16);
        int chipX = pad + headTitleW + S(12);
        int chipY = headTop + (headH - chipH) / 2;
        RECT chip{chipX, chipY, chipX + chipW, chipY + chipH};
        theme::FillRound(dc, chip, chipH / 2, g_notch.cRaised);
        DrawNotchLabel(dc, countText, chip, g_notch.calmMetaBold, g_notch.cSecondary, 1);
    }

    RECT search{width - pad - S(238), headTop, width - pad, headTop + headH};
    bool editingSearch = g_notch.clipEditSearch;
    bool searchHot = editingSearch || ActionHot(A_ClipSearch, 0);
    theme::FillRound(dc, search, headH / 2, searchHot ? g_notch.cRaisedHover : g_notch.cRaised);
    theme::StrokeRound(dc, search, headH / 2, editingSearch ? kBlue : g_notch.cHairline,
                       editingSearch ? 1.4f : 1.0f);
    {
        // Vector magnifier: hairline ring plus handle, crisper than a glyph.
        int gcx = search.left + S(15);
        int gcy = (search.top + search.bottom) / 2;
        int gr = S(5);
        Gdiplus::Graphics g(dc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        Gdiplus::Pen gp(ToGdiColor(searchHot ? g_notch.cSecondary : g_notch.cMuted),
                        static_cast<Gdiplus::REAL>(std::max(1, S(1))));
        gp.SetStartCap(Gdiplus::LineCapRound);
        gp.SetEndCap(Gdiplus::LineCapRound);
        g.DrawEllipse(&gp, gcx - gr, gcy - gr, gr * 2, gr * 2);
        g.DrawLine(&gp, Gdiplus::Point(gcx + gr - S(1), gcy + gr - S(1)),
                   Gdiplus::Point(gcx + gr + S(3), gcy + gr + S(3)));
    }
    bool hasQuery = !g_notch.clipSearch.empty();
    int searchTextX = search.left + S(28);
    if (editingSearch) {
        // Inline editing: draft text plus blinking caret, clipped to the pill.
        int savedDC = SaveDC(dc);
        HRGN pillClip = CreateRoundRectRgn(search.left, search.top, search.right + 1,
                                           search.bottom + 1, headH, headH);
        SelectClipRgn(dc, pillClip);
        int caretW = measure(g_notch.clipEditText.substr(0,
                                                         static_cast<size_t>(g_notch.clipEditCaret)),
                             g_notch.calmBody);
        int availW = search.right - S(8) - searchTextX;
        int off = caretW > availW - S(4) ? caretW - (availW - S(4)) : 0;
        bool emptyDraft = g_notch.clipEditText.empty();
        DrawNotchLabel(dc, emptyDraft ? L"Search clips" : g_notch.clipEditText,
                       RECT{searchTextX - off, search.top, search.right - S(8) - off,
                            search.bottom},
                       g_notch.calmBody, emptyDraft ? g_notch.cMuted : g_notch.cText, 0);
        if ((GetTickCount64() / 530) % 2 == 0) {
            int cxp = searchTextX - off + caretW;
            theme::FillSolid(dc,
                             RECT{cxp, search.top + S(7), cxp + std::max(1, S(1)),
                                  search.bottom - S(7)},
                             g_notch.cText);
        }
        RestoreDC(dc, savedDC);
        DeleteObject(pillClip);
    } else {
        DrawNotchLabel(dc, hasQuery ? g_notch.clipSearch : L"Search clips",
                       RECT{searchTextX, search.top,
                            search.right - (hasQuery ? S(26) : S(10)), search.bottom},
                       g_notch.calmBody, hasQuery ? g_notch.cText : g_notch.cMuted, 0);
    }
    RegAction(search, A_ClipSearch, 0);
    if (hasQuery && !editingSearch) {
        RECT clearSearch{search.right - S(26), search.top + S(5), search.right - S(5),
                         search.bottom - S(5)};
        bool ch = ActionHot(A_ClipSearchClear, 0);
        if (ch) theme::FillRound(dc, clearSearch, S(9), g_notch.cRaisedHover);
        DrawNotchLabel(dc, L"\xD7", clearSearch, g_notch.calmBodyBold,
                       ch ? RGB(0xF0, 0x6A, 0x6A) : g_notch.cMuted, 1);
        RegAction(clearSearch, A_ClipSearchClear, 0);
    }

    // ---- Filters + row actions ---------------------------------------------
    struct FT {
        const wchar_t* name;
        int f;
    };
    static const FT kFilters[5] = {{L"All", 0}, {L"Pinned", 1}, {L"Text", 2},
                                   {L"Images", 3}, {L"Files", 4}};
    const int segY = S(86);
    const int segH = S(26);
    const int segPadX = S(11);
    int segWidths[5] = {0, 0, 0, 0, 0};
    int segTotal = 0;
    for (int i = 0; i < 5; ++i) {
        segWidths[i] = measure(kFilters[i].name, g_notch.calmBodyBold) + segPadX * 2;
        segTotal += segWidths[i];
    }
    theme::FillRound(dc, RECT{pad, segY, pad + segTotal, segY + segH}, segH / 2,
                     g_notch.cRaised);
    int fx = pad;
    for (int i = 0; i < 5; ++i) {
        bool on = g_notch.clipFilter == kFilters[i].f;
        RECT seg{fx, segY, fx + segWidths[i], segY + segH};
        RECT pill{seg.left + S(2), seg.top + S(2), seg.right - S(2), seg.bottom - S(2)};
        int pillRad = (pill.bottom - pill.top) / 2;
        if (on) {
            theme::FillRound(dc, pill, pillRad, RGB(0xF5, 0xF5, 0xF7));
        } else if (ActionHot(A_ClipFilter, kFilters[i].f)) {
            theme::FillRound(dc, pill, pillRad, g_notch.cRaisedHover);
        }
        DrawNotchLabel(dc, kFilters[i].name, seg,
                       on ? g_notch.calmBodyBold : g_notch.calmBody,
                       on ? RGB(0x12, 0x12, 0x14) : g_notch.cSecondary, 1);
        RegAction(seg, A_ClipFilter, kFilters[i].f);
        fx += segWidths[i];
    }
    if (!g_notch.clipEditAdd) {
        int addW = S(76);
        RECT addR{width - pad - addW, segY, width - pad, segY + segH};
        if (!g_notch.clips.empty()) {
            int clearW = measure(L"Clear", g_notch.calmBody) + S(24);
            RECT clearR{addR.left - S(10) - clearW, segY, addR.left - S(10), segY + segH};
            bool ch = ActionHot(A_ClipClear, 0);
            if (ch) theme::FillRound(dc, clearR, segH / 2, g_notch.cRaisedHover);
            DrawNotchLabel(dc, L"Clear", clearR, g_notch.calmBody,
                           ch ? RGB(0xF0, 0x6A, 0x6A) : g_notch.cMuted, 1);
            RegAction(clearR, A_ClipClear, 0);
        }
        Btn(dc, addR, L"+ Add", A_ClipAddText, 0, 1);
    }

    int hairY = S(124);
    theme::FillSolid(dc, RECT{pad, hairY, width - pad, hairY + 1}, g_notch.cHairline);
    int contentY = S(136);

    const int previewH = S(150);
    const int previewW = S(388);
    RECT previewTile{pad, contentY, pad + previewW, contentY + previewH};
    const int infoX = previewTile.right + S(18);
    const int infoR = width - pad;
    const int actionH = S(30);
    const int actionY = contentY + previewH - actionH;

    int chipX = infoX;
    int chipY = contentY + S(2);
    auto drawChip = [&](const std::wstring& label, COLORREF bg, COLORREF fg) {
        int w = measure(label, g_notch.calmMetaBold) + S(16);
        RECT r{chipX, chipY, chipX + w, chipY + S(20)};
        theme::FillRound(dc, r, S(10), bg);
        DrawNotchLabel(dc, label, r, g_notch.calmMetaBold, fg, 1);
        chipX += w + S(6);
    };

    auto firstLine = [](const std::wstring& t) {
        std::wstring f = t.substr(0, t.find_first_of(L"\r\n"));
        for (auto& ch : f)
            if (ch == L'\t') ch = L' ';
        return Trim(f);
    };
    static std::map<std::wstring, Gdiplus::Bitmap*> thumbCache;
    auto loadThumb = [&](const std::wstring& path) -> Gdiplus::Bitmap* {
        auto it = thumbCache.find(path);
        if (it != thumbCache.end()) return it->second;
        auto* nb = new Gdiplus::Bitmap(path.c_str());
        if (nb->GetLastStatus() == Gdiplus::Ok) {
            thumbCache[path] = nb;
            return nb;
        }
        delete nb;
        return nullptr;
    };
    auto drawCover = [&](Gdiplus::Bitmap* bmp, const RECT& rc, int rad) {
        RoundedClipGuard guard(dc, rc, rad);
        Gdiplus::Graphics& g = guard.g;
        g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        UINT bw = bmp->GetWidth(), bh = bmp->GetHeight();
        if (bw && bh) {
            int pw = rc.right - rc.left, ph = rc.bottom - rc.top;
            double scale = std::max(static_cast<double>(pw) / bw, static_cast<double>(ph) / bh);
            int dw = static_cast<int>(bw * scale), dh = static_cast<int>(bh * scale);
            g.DrawImage(bmp, Gdiplus::Rect(rc.left - (dw - pw) / 2, rc.top - (dh - ph) / 2, dw,
                                           dh));
        }
    };
    auto drawDocIcon = [&](const RECT& rc, COLORREF col) {
        int w = S(26), hgt = S(34), fold = S(9);
        int x0 = (rc.left + rc.right) / 2 - w / 2;
        int y0 = (rc.top + rc.bottom) / 2 - hgt / 2;
        Gdiplus::Graphics g(dc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        Gdiplus::Pen pen(ToGdiColor(col), static_cast<Gdiplus::REAL>(std::max(1, S(2))));
        pen.SetLineJoin(Gdiplus::LineJoinRound);
        Gdiplus::GraphicsPath doc;
        doc.AddLine(Gdiplus::Point(x0, y0), Gdiplus::Point(x0 + w - fold, y0));
        doc.AddLine(Gdiplus::Point(x0 + w - fold, y0), Gdiplus::Point(x0 + w, y0 + fold));
        doc.AddLine(Gdiplus::Point(x0 + w, y0 + fold), Gdiplus::Point(x0 + w, y0 + hgt));
        doc.AddLine(Gdiplus::Point(x0 + w, y0 + hgt), Gdiplus::Point(x0, y0 + hgt));
        doc.AddLine(Gdiplus::Point(x0, y0 + hgt), Gdiplus::Point(x0, y0));
        doc.CloseFigure();
        g.DrawPath(&pen, &doc);
        Gdiplus::GraphicsPath foldPath;
        foldPath.AddLine(Gdiplus::Point(x0 + w - fold, y0),
                         Gdiplus::Point(x0 + w - fold, y0 + fold));
        foldPath.AddLine(Gdiplus::Point(x0 + w - fold, y0 + fold),
                         Gdiplus::Point(x0 + w, y0 + fold));
        g.DrawPath(&pen, &foldPath);
        g.DrawLine(&pen, Gdiplus::Point(x0 + S(6), y0 + S(16)),
                   Gdiplus::Point(x0 + w - S(6), y0 + S(16)));
        g.DrawLine(&pen, Gdiplus::Point(x0 + S(6), y0 + S(23)),
                   Gdiplus::Point(x0 + w - S(10), y0 + S(23)));
    };
    auto drawStar = [&](int cx, int cy, int r, COLORREF col) {
        Gdiplus::PointF pts[10];
        for (int k = 0; k < 10; ++k) {
            double a = -3.14159265358979323846 / 2.0 +
                       static_cast<double>(k) * 3.14159265358979323846 / 5.0;
            double rr = (k % 2 == 0) ? r : r * 0.45;
            pts[k] = Gdiplus::PointF(static_cast<Gdiplus::REAL>(cx + std::cos(a) * rr),
                                     static_cast<Gdiplus::REAL>(cy + std::sin(a) * rr));
        }
        Gdiplus::Graphics g(dc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        Gdiplus::GraphicsPath star;
        star.AddLines(pts, 10);
        star.CloseFigure();
        Gdiplus::SolidBrush b(ToGdiColor(col));
        g.FillPath(&b, &star);
    };

    // ---- Inline "add clip" composer ----------------------------------------
    if (g_notch.clipEditAdd) {
        // The writing surface fills the panel height (no strip while
        // composing), so the mode reads as a full editor rather than a small
        // card stranded above empty space.
        RECT addTile{previewTile.left, previewTile.top, previewTile.right, bottom};
        int addActionY = bottom - actionH;
        theme::FillRound(dc, addTile, S(12), g_notch.cRaised);
        theme::StrokeRound(dc, addTile, S(12), kBlue, 1.4f);
        RegAction(addTile, A_ClipAddField, 0);
        int savedDCa = SaveDC(dc);
        HRGN tileClip = CreateRoundRectRgn(addTile.left, addTile.top, addTile.right + 1,
                                           addTile.bottom + 1, S(24), S(24));
        SelectClipRgn(dc, tileClip);
        int tx = addTile.left + S(16);
        int ty = addTile.top + S(14);
        int lineH = S(19);
        bool emptyDraft = g_notch.clipEditText.empty();
        DrawNotchLabel(dc, emptyDraft ? L"Type or paste text" : g_notch.clipEditText,
                       RECT{tx, ty, addTile.right - S(16), ty + lineH}, g_notch.calmBody,
                       emptyDraft ? g_notch.cMuted : g_notch.cText, 0);
        if ((GetTickCount64() / 530) % 2 == 0) {
            int cx = tx;
            if (!emptyDraft) {
                cx += measure(g_notch.clipEditText.substr(
                                  0, static_cast<size_t>(g_notch.clipEditCaret)),
                              g_notch.calmBody);
            }
            theme::FillSolid(dc,
                             RECT{cx, ty + S(1), cx + std::max(1, S(1)), ty + lineH - S(2)},
                             g_notch.cText);
        }
        DrawNotchLabel(dc, L"Enter saves this clip. Esc discards it.",
                       RECT{tx, addTile.bottom - S(32), addTile.right - S(16),
                            addTile.bottom - S(12)},
                       g_notch.calmMeta, g_notch.cMuted, 0);
        RestoreDC(dc, savedDCa);
        DeleteObject(tileClip);

        drawChip(L"NEW CLIP", RGB(0x10, 0x18, 0x26), RGB(0x8F, 0xB6, 0xFF));
        DrawNotchLabel(dc, L"New clip",
                       RECT{infoX, contentY + S(30), infoR, contentY + S(54)}, SerifFont(),
                       g_notch.cText, 0);
        DrawNotchLabel(dc, L"Nothing is captured until you save.",
                       RECT{infoX, contentY + S(56), infoR, contentY + S(74)},
                       g_notch.calmMeta, g_notch.cMuted, 0);
        Btn(dc, RECT{infoX, addActionY, infoX + S(116), addActionY + actionH}, L"Save",
            A_ClipAddSave, 0, 1);
        Btn(dc, RECT{infoX + S(122), addActionY, infoR, addActionY + actionH}, L"Cancel",
            A_ClipAddCancel, 0, 0);
        return;
    }

    if (idxs.empty()) {
        int midY = (contentY + bottom) / 2;
        int rcx = width / 2;
        int ring = S(23);
        RECT ringR{rcx - ring, midY - S(56) - ring, rcx + ring, midY - S(56) + ring};
        theme::FillEllipse(dc, ringR, g_notch.cRaised);
        theme::StrokeRound(dc, ringR, ring, g_notch.cHairline, 1.0f);
        int gw = S(18), gh = S(22);
        int gx = rcx - gw / 2, gy = midY - S(56) - gh / 2;
        theme::StrokeRound(dc, RECT{gx, gy, gx + gw, gy + gh}, S(3), g_notch.cSecondary, 1.6f);
        theme::FillRound(dc, RECT{rcx - S(4), gy - S(2), rcx + S(4), gy + S(4)}, S(2),
                         g_notch.cSecondary);
        bool bare = g_notch.clipFilter == 0 && g_notch.clipSearch.empty();
        DrawNotchLabel(dc, bare ? L"Nothing copied yet" : L"No clips match",
                       RECT{pad, midY - S(18), width - pad, midY + S(6)},
                       g_notch.calmBodyBold, g_notch.cSecondary, 1);
        DrawNotchLabel(dc,
                       bare ? L"Copy text, an image or files and it lands here."
                            : L"Try another search or filter.",
                       RECT{pad, midY + S(8), width - pad, midY + S(28)},
                       g_notch.calmMeta, g_notch.cMuted, 1);
        return;
    }

    // ---- Preview card ------------------------------------------------------
    int previewIdx = -1;
    for (int i : idxs) {
        if (ActionHot(A_ClipCopy, i)) {
            previewIdx = i;
            break;
        }
    }
    if (previewIdx < 0 && g_notch.clipPreview >= 0 &&
        std::find(idxs.begin(), idxs.end(), g_notch.clipPreview) != idxs.end()) {
        previewIdx = g_notch.clipPreview;
    }
    if (previewIdx < 0) previewIdx = idxs[0];
    g_notch.clipPreview = previewIdx;
    ClipItem& pc = g_notch.clips[static_cast<size_t>(previewIdx)];
    bool cardHot = ActionHot(A_ClipCopy, previewIdx);

    if (pc.kind == 1) {
        Gdiplus::Bitmap* bmp = loadThumb(pc.text);
        if (bmp) {
            drawCover(bmp, previewTile, S(12));
        } else {
            theme::FillRound(dc, previewTile, S(12), g_notch.cRaised);
            drawDocIcon(previewTile, g_notch.cSecondary);
        }
        theme::StrokeRound(dc, previewTile, S(12),
                           cardHot ? g_notch.cSecondary : g_notch.cHairline, 1.0f);
        if (!pc.extra.empty()) {
            std::wstring dims = pc.extra;
            for (auto& ch : dims)
                if (ch == L'x') ch = L'\xD7';
            int dimsW = measure(dims, g_notch.calmMetaBold);
            int chipH2 = S(20);
            RECT chip{previewTile.left + S(10), previewTile.bottom - S(10) - chipH2,
                      previewTile.left + S(10) + dimsW + S(18),
                      previewTile.bottom - S(10)};
            theme::FillRound(dc, chip, chipH2 / 2, RGB(0x0C, 0x0C, 0x0E));
            DrawNotchLabel(dc, dims, chip, g_notch.calmMetaBold, RGB(0xE8, 0xE8, 0xEC), 1);
        }
    } else if (pc.kind == 2) {
        theme::FillRound(dc, previewTile, S(12), g_notch.cRaised);
        drawDocIcon(previewTile, g_notch.cSecondary);
        std::wstring fname = FileNameOf(pc.text);
        if (!fname.empty()) {
            DrawNotchLabel(dc, fname,
                           RECT{previewTile.left + S(16), previewTile.bottom - S(36),
                                previewTile.right - S(16), previewTile.bottom - S(12)},
                           g_notch.calmMeta, g_notch.cSecondary, 1);
        }
        theme::StrokeRound(dc, previewTile, S(12),
                           cardHot ? g_notch.cSecondary : g_notch.cHairline, 1.0f);
    } else {
        theme::FillRound(dc, previewTile, S(12), g_notch.cRaised);
        DrawTextLines(dc, pc.text,
                      RECT{previewTile.left + S(16), previewTile.top + S(12),
                           previewTile.right - S(16), previewTile.bottom - S(12)},
                      g_notch.calmBody, g_notch.cText, S(19), false);
        theme::StrokeRound(dc, previewTile, S(12),
                           cardHot ? g_notch.cSecondary : g_notch.cHairline, 1.0f);
    }
    RegAction(previewTile, A_ClipCopy, previewIdx);

    // ---- Info column -------------------------------------------------------
    if (pc.kind == 1) {
        drawChip(L"IMAGE", RGB(0x10, 0x18, 0x26), RGB(0x8F, 0xB6, 0xFF));
    } else if (pc.kind == 2) {
        drawChip(L"FILE", RGB(0x0F, 0x1F, 0x16), RGB(0x7F, 0xD7, 0x9B));
    } else {
        drawChip(L"TEXT", g_notch.cRaisedHover, g_notch.cSecondary);
    }
    if (pc.pinned) drawChip(L"PINNED", RGB(0x10, 0x18, 0x26), RGB(0x8F, 0xB6, 0xFF));

    std::wstring title = pc.kind == 0 ? firstLine(pc.text) : FileNameOf(pc.text);
    if (title.empty()) title = pc.text;
    int titleY = contentY + S(30);
    DrawTextLines(dc, title, RECT{infoX, titleY, infoR, titleY + S(46)}, SerifFont(),
                  g_notch.cText, S(21), false);

    std::wstring meta;
    if (pc.kind == 1) {
        meta = pc.extra.empty() ? L"Image" : pc.extra + L" pixels";
        for (auto& ch : meta)
            if (ch == L'x') ch = L'\xD7';
    } else if (pc.kind == 2) {
        size_t slash = pc.text.find_last_of(L"\\/");
        std::wstring folder = slash == std::wstring::npos ? L"" : pc.text.substr(0, slash);
        size_t prev = folder.find_last_of(L"\\/");
        std::wstring fname = prev == std::wstring::npos ? folder : folder.substr(prev + 1);
        meta = fname.empty() ? pc.extra : fname + L" \xB7 " + pc.extra;
    } else {
        int lineCount = 1;
        for (auto ch : pc.text)
            if (ch == L'\n') ++lineCount;
        meta = std::to_wstring(pc.text.size()) +
               (pc.text.size() == 1 ? L" character" : L" characters") + L" \xB7 " +
               std::to_wstring(lineCount) + (lineCount == 1 ? L" line" : L" lines");
    }
    DrawNotchLabel(dc, meta, RECT{infoX, titleY + S(48), infoR, titleY + S(68)},
                   g_notch.calmMeta, g_notch.cMuted, 0);

    Btn(dc, RECT{infoX, actionY, infoX + S(110), actionY + actionH}, L"Copy", A_ClipCopy,
        previewIdx, 1);
    Btn(dc, RECT{infoX + S(114), actionY, infoX + S(180), actionY + actionH},
        pc.pinned ? L"Unpin" : L"Pin", A_ClipPin, previewIdx, 0);
    Btn(dc, RECT{infoX + S(184), actionY, infoR, actionY + actionH}, L"Delete", A_ClipDel,
        previewIdx, 2);

    // ---- Thumbnail strip ---------------------------------------------------
    int thumbH = S(62);
    int thumbGap = S(8);
    int stripY = bottom - S(4) - S(10) - thumbH;
    int thumbW = (width - pad * 2 - thumbGap * 5) / 6;
    int visibleThumbs = std::max(1, (width - pad * 2 + thumbGap) / (thumbW + thumbGap));
    int maxScroll = std::max(0, static_cast<int>(idxs.size()) - visibleThumbs);
    g_notch.clipMaxScroll = maxScroll;
    if (g_notch.clipScroll > maxScroll) g_notch.clipScroll = maxScroll;
    if (g_notch.clipScroll < 0) g_notch.clipScroll = 0;
    for (int vi = 0; vi < visibleThumbs; ++vi) {
        int flat = g_notch.clipScroll + vi;
        if (flat >= static_cast<int>(idxs.size())) break;
        int i = idxs[static_cast<size_t>(flat)];
        ClipItem& c = g_notch.clips[static_cast<size_t>(i)];
        int tx = pad + vi * (thumbW + thumbGap);
        RECT thumb{tx, stripY, tx + thumbW, stripY + thumbH};
        bool hot = ActionHot(A_ClipCopy, i) || ActionHot(A_ClipPin, i) ||
                   ActionHot(A_ClipDel, i);
        bool selected = i == previewIdx;
        COLORREF bg = (selected || hot) ? g_notch.cRaisedHover : g_notch.cRaised;
        if (c.kind == 1) {
            Gdiplus::Bitmap* bmp = loadThumb(c.text);
            if (bmp) {
                drawCover(bmp, thumb, S(10));
            } else {
                theme::FillRound(dc, thumb, S(10), bg);
                drawDocIcon(thumb, g_notch.cSecondary);
            }
        } else if (c.kind == 2) {
            theme::FillRound(dc, thumb, S(10), bg);
            drawDocIcon(thumb, g_notch.cSecondary);
        } else {
            theme::FillRound(dc, thumb, S(10), bg);
            DrawTextLines(dc, c.text,
                          RECT{thumb.left + S(9), thumb.top + S(7), thumb.right - S(9),
                               thumb.bottom - S(7)},
                          g_notch.calmMeta, selected ? g_notch.cText : g_notch.cSecondary,
                          S(15), false);
        }
        if (selected) {
            theme::StrokeRound(dc, thumb, S(10), kBlue, 1.5f);
        } else if (hot) {
            theme::StrokeRound(dc, thumb, S(10), g_notch.cMuted, 1.0f);
        } else if (c.kind != 1) {
            theme::StrokeRound(dc, thumb, S(10), g_notch.cHairline, 1.0f);
        }
        if (c.pinned) {
            int r = S(9);
            int bcx = thumb.right - S(6) - r;
            int bcy = thumb.top + S(6) + r;
            theme::FillEllipse(dc, RECT{bcx - r, bcy - r, bcx + r, bcy + r},
                               RGB(0x0E, 0x0E, 0x10));
            drawStar(bcx, bcy, S(5), kBlue);
        }
        RegAction(thumb, A_ClipCopy, i);
    }
    // Slim scrollbar under the strip (draggable; the wheel scrolls too).
    if (maxScroll > 0) {
        int sbY = bottom - S(3);
        RECT track{pad, sbY, width - pad, sbY + S(3)};
        theme::FillRound(dc, track, S(2), g_notch.cHairline);
        int trackW = track.right - track.left;
        int sbThumbW =
            std::max(S(40), trackW * visibleThumbs / std::max(1, static_cast<int>(idxs.size())));
        int sbThumbX = track.left + (trackW - sbThumbW) * g_notch.clipScroll / maxScroll;
        RECT sbThumb{sbThumbX, track.top, sbThumbX + sbThumbW, track.bottom};
        theme::FillRound(dc, sbThumb, S(2),
                         g_notch.clipDrag ? g_notch.cText : g_notch.cMuted);
        RegAction(track, A_ClipScrollTrack, 0);
    }
}










void PaintScreenById(HDC dc, int width, int height, int scr) {
    switch (scr) {
    case SCR_CLIP: PaintClipboard(dc, width, height); break;
    case SCR_TIMER: PaintTimer(dc, width, height); break;
    default: PaintHome(dc, width, height); break;
    }
}


void SwitchScreen(int to) {
    if (to < 0 || to >= kScreenCount) to = SCR_HOME;
    if (to == g_notch.screen && !g_notch.transitioning) return;
    if (g_notch.transitioning) {
        g_notch.screen = to;
        g_notch.transitioning = false;
    } else {
        g_notch.transFrom = g_notch.screen;
        g_notch.screen = to;
        g_notch.transStart = GetTickCount64();
        g_notch.transitioning = true;
    }
    // Panel height follows the screen. Mid-flight is fine: the spring
    // retargets keeping its velocity.
    if (g_notch.expanded) RetargetToTarget();
    if (g_notch.hwnd) InvalidateRect(g_notch.hwnd, nullptr, FALSE);
}

void StartCustomTimerMs(ULONGLONG ms) {
    if (ms == 0) return;
    if (static_cast<int>(g_notch.timers.size()) >= 8) {
        for (size_t i = 0; i < g_notch.timers.size(); ++i) {
            if (g_notch.timers[i].state == 3) {
                g_notch.timers.erase(g_notch.timers.begin() + static_cast<std::ptrdiff_t>(i));
                break;
            }
        }
        if (static_cast<int>(g_notch.timers.size()) >= 8) return;
    }
    CountdownTimer t;
    t.total = ms;
    t.deadline = GetTickCount64() + ms;
    t.state = 1;
    g_notch.timers.push_back(t);
    if (g_notch.hwnd) InvalidateRect(g_notch.hwnd, nullptr, FALSE);
}

void StartTimerMinutes(int minutes) {
    StartCustomTimerMs(static_cast<ULONGLONG>(minutes) * 60ULL * 1000ULL);
}

void FinishTimerAt(int index) {
    if (index < 0 || index >= static_cast<int>(g_notch.timers.size())) return;
    g_notch.timers[static_cast<size_t>(index)].state = 3;
    g_notch.timerMode = 0;
    g_notch.peekUntil = GetTickCount64() + 6000;
    SwitchScreen(SCR_TIMER);
    if (!g_notch.expanded) Expand(false);
    MessageBeep(MB_OK);
    if (g_notch.hwnd) InvalidateRect(g_notch.hwnd, nullptr, FALSE);
}


void RenderNotch(HDC dc, int width, int height, int dstX = 0) {
    if (width <= 0 || height <= 0) return;
    RECT rc{0, 0, width, height};

    HDC memory = CreateCompatibleDC(dc);
    HBITMAP bitmap = CreateCompatibleBitmap(dc, width, height);
    HGDIOBJ old = SelectObject(memory, bitmap);

    {
        Gdiplus::Graphics clearG(memory);
        clearG.Clear(Gdiplus::Color(0, 0, 0, 0));
    }

    double expandedW = ExpandedWidth();
    double collapsedW = CollapsedSize().w;
    double f = 0;
    if (expandedW > collapsedW) {
        f = (g_notch.curW - collapsedW) / (expandedW - collapsedW);
        if (f < 0) f = 0;
        if (f > 1) f = 1;
    }

    int radius = RadiusFor(static_cast<double>(rc.right), rc.bottom);
    int topRadius = TopRadiusFor(rc.right, rc.bottom);
    {
        Gdiplus::Graphics g(memory);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        Gdiplus::GraphicsPath path;
        // Extend 2px above the surface: a path edge exactly at y=0 leaves
        // the top row mostly transparent, showing a 1px gap at the screen edge.
        AddNotchPath(path, 0, -2, rc.right, rc.bottom + 2, topRadius, radius);
        // No drawn drop shadow: this render surface is cropped to the pill,
        // so offset shadow steps only survived as banded crescents along
        // the bottom corners (the visible "shadow line" artifact). The
        // antialiased path edge alone gives a clean, smooth corner.
        bool musicAmbient = g_notch.screen == SCR_HOME ||
                            (g_notch.transitioning && g_notch.transFrom == SCR_HOME);
        if (musicAmbient && g_notch.music.hasTint) {
            COLORREF topC = LerpColor(g_notch.music.tintTop, g_notch.cPillTop, 1.0 - f);
            topC = LerpColor(topC, RGB(0, 0, 0), 0.45);
            COLORREF botC = LerpColor(g_notch.music.tintBottom, g_notch.cPillBottom, 1.0 - f * 0.92);
            botC = LerpColor(botC, RGB(0, 0, 0), 0.6);
            Gdiplus::LinearGradientBrush gradient(
                Gdiplus::PointF(0.0f, 0.0f),
                Gdiplus::PointF(0.0f, static_cast<Gdiplus::REAL>(rc.bottom)), ToGdiColor(topC),
                ToGdiColor(botC));
            g.FillPath(&gradient, &path);
        } else {
            Gdiplus::LinearGradientBrush gradient(
                Gdiplus::PointF(0.0f, 0.0f),
                Gdiplus::PointF(0.0f, static_cast<Gdiplus::REAL>(rc.bottom)),
                ToGdiColor(g_notch.cPillTop), ToGdiColor(g_notch.cPillBottom));
            g.FillPath(&gradient, &path);
        }
    }

    int saved = SaveDC(memory);
    HRGN clip = ShapeRegion(rc.right, rc.bottom, topRadius, radius, 2);
    if (clip) SelectClipRgn(memory, clip);

    auto drawGlow = [&]() {
        bool musicAmbient = g_notch.screen == SCR_HOME ||
                            (g_notch.transitioning && g_notch.transFrom == SCR_HOME);
        if (!musicAmbient || !g_notch.music.hasTint ||
            g_notch.animating) return; // glow is ambient dressing; skip mid-morph (it's a soft radial tint, restore is invisible)
        int cx = S(80);
        int cy = S(90);
        int rx = S(180);
        int ry = S(130);
        Gdiplus::Graphics g(memory);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        Gdiplus::GraphicsPath ellipse;
        ellipse.AddEllipse(cx - rx, cy - ry, rx * 2, ry * 2);
        Gdiplus::PathGradientBrush glowBrush(&ellipse);
        COLORREF tint = g_notch.music.tintMid;
        Gdiplus::Color center(static_cast<BYTE>(65.0 * f),
                              static_cast<BYTE>(tint & 0xFF),
                              static_cast<BYTE>((tint >> 8) & 0xFF),
                              static_cast<BYTE>((tint >> 16) & 0xFF));
        Gdiplus::Color surround(0, 0, 0, 0);
        int count = 1;
        glowBrush.SetCenterColor(center);
        glowBrush.SetSurroundColors(&surround, &count);
        g.FillPath(&glowBrush, &ellipse);
    };

    g_notch.actions.clear();
    auto paintScreen = [&](HDC target, int scr) {
        PaintScreenById(target, rc.right, rc.bottom, scr);
    };

    if (!g_notch.expanded && f < 0.55) {
        DrawCollapsed(memory, rc.right, rc.bottom);
    } else if (g_notch.expanded && f >= 0.55) {
        drawGlow();
        if (g_notch.transitioning) {
            paintScreen(memory, g_notch.transFrom);
            double t = static_cast<double>(GetTickCount64() - g_notch.transStart) / 240.0;
            if (t < 0.0) t = 0.0;
            if (t > 1.0) t = 1.0;
            double ease = 1.0 - std::pow(1.0 - t, 3.0);
            if (ease > 0.01) {
                HDC tmpDC = CreateCompatibleDC(memory);
                HBITMAP tmpBmp = CreateCompatibleBitmap(memory, rc.right, rc.bottom);
                HGDIOBJ told = SelectObject(tmpDC, tmpBmp);
                SelectClipRgn(tmpDC, clip);
                paintScreen(tmpDC, g_notch.screen);
                SelectClipRgn(tmpDC, nullptr);
                SelectObject(tmpDC, told);
                {
                    Gdiplus::Bitmap incoming(tmpBmp, nullptr);
                    Gdiplus::Graphics g2(memory);
                    g2.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
                    Gdiplus::ImageAttributes attrs;
                    Gdiplus::ColorMatrix cm{};
                    cm.m[0][0] = cm.m[1][1] = cm.m[2][2] = 1.0f;
                    cm.m[3][3] = static_cast<Gdiplus::REAL>(ease);
                    attrs.SetColorMatrix(&cm);
                    g2.DrawImage(&incoming, Gdiplus::Rect(0, 0, rc.right, rc.bottom), 0, 0,
                                 rc.right, rc.bottom, Gdiplus::UnitPixel, &attrs);
                }
                DeleteObject(tmpBmp);
                DeleteDC(tmpDC);
            }
        } else {
            paintScreen(memory, g_notch.screen);
        }
    } else if (g_notch.expanded) {
        DrawCollapsed(memory, rc.right, rc.bottom);
    } else {
        drawGlow();
        paintScreen(memory, g_notch.screen);
    }

    if (g_notch.expanded && f >= 0.55 && !g_suppressChrome) {
        DrawChrome(memory, rc.right);
    }

    RestoreDC(memory, saved);
    DeleteObject(clip);

    BitBlt(dc, dstX, 0, rc.right, rc.bottom, memory, 0, 0, SRCCOPY);
    SelectObject(memory, old);
    DeleteObject(bitmap);
    DeleteDC(memory);
}

void PresentFrame(int w, int h) {
    HWND hwnd = g_notch.hwnd;
    if (!hwnd || w < 1 || h < 1) return;

    // One constant max-size surface for the notch's lifetime: recreating the
    // DIB (or shape region) every animation frame makes DWM composite a
    // stale/washed frame, which reads as a background flash while expanding.
    int allocW = S(kPanelW) + S(140);
    int allocH = S(kPanelH) + S(48);
    if (!g_notch.dibDC || g_notch.dibW < w || g_notch.dibH < h) {
        if (g_notch.dibDC) {
            if (g_notch.dibOld) SelectObject(g_notch.dibDC, g_notch.dibOld);
            DeleteDC(g_notch.dibDC);
            g_notch.dibDC = nullptr;
        }
        if (g_notch.dib) {
            DeleteObject(g_notch.dib);
            g_notch.dib = nullptr;
        }
        int bw = std::max(allocW, w);
        int bh = std::max(allocH, h);
        g_notch.dibDC = CreateCompatibleDC(nullptr);
        if (!g_notch.dibDC) return;
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(bmi.bmiHeader);
        bmi.bmiHeader.biWidth = bw;
        bmi.bmiHeader.biHeight = -bh;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        g_notch.dib = CreateDIBSection(g_notch.dibDC, &bmi, DIB_RGB_COLORS, &g_notch.dibBits,
                                       nullptr, 0);
        if (!g_notch.dib) return;
        g_notch.dibOld = SelectObject(g_notch.dibDC, g_notch.dib);
        g_notch.dibW = bw;
        g_notch.dibH = bh;
    }

    // The window keeps ONE constant size (the max surface) for its whole
    // life; only the pill drawn inside it animates. DWM crossfades layered
    // windows whose size changes, which was the background flash on expand.
    int winW = g_notch.dibW;
    int winH = g_notch.dibH;
    int offsetX = (winW - w) / 2;
    if (offsetX < 0) offsetX = 0;

    std::memset(g_notch.dibBits, 0, static_cast<size_t>(winW) * static_cast<size_t>(winH) * 4);
    RenderNotch(g_notch.dibDC, w, h, offsetX);

    // Frosted tabs pill: blur the notch panel rendered underneath (no
    // chrome), tint it, and composite it UNDER the icons — fully opaque,
    // so nothing behind the notch ever shows through the pill.
    RECT glassCluster{S(18), S(3), S(18) + S(22) * 3 + S(5) * 2 + S(4), S(3) + S(22) + S(4)};
    bool hasGlass = g_notch.expanded;
    if (hasGlass) {
        static HDC tmpDC = nullptr;
        static HBITMAP tmpBmp = nullptr;
        static HGDIOBJ tmpOld = nullptr;
        static void* tmpBits = nullptr;
        static int tmpW = 0, tmpH = 0;
        if (!tmpDC || tmpW != winW || tmpH != winH) {
            if (tmpDC) {
                if (tmpOld) SelectObject(tmpDC, tmpOld);
                DeleteDC(tmpDC);
                tmpDC = nullptr;
            }
            if (tmpBmp) {
                DeleteObject(tmpBmp);
                tmpBmp = nullptr;
            }
            tmpDC = CreateCompatibleDC(nullptr);
            BITMAPINFO bmi{};
            bmi.bmiHeader.biSize = sizeof(bmi.bmiHeader);
            bmi.bmiHeader.biWidth = winW;
            bmi.bmiHeader.biHeight = -winH;
            bmi.bmiHeader.biPlanes = 1;
            bmi.bmiHeader.biBitCount = 32;
            bmi.bmiHeader.biCompression = BI_RGB;
            tmpBmp = CreateDIBSection(tmpDC, &bmi, DIB_RGB_COLORS, &tmpBits, nullptr, 0);
            if (tmpBmp) tmpOld = SelectObject(tmpDC, tmpBmp);
            tmpW = winW;
            tmpH = winH;
        }
        if (tmpDC && tmpBmp && tmpBits) {
            // While morphing, blur the frame just rendered into the main
            // DIB instead of rendering the whole panel a second time into
            // the temp DIB (the cluster icons are redrawn sharp below
            // either way, and mid-flight nobody can tell). The exact
            // isolated-chrome render runs again once the spring settles.
            bool cheapGlass = g_notch.animating;
            BYTE* src = static_cast<BYTE*>(g_notch.dibBits);
            if (!cheapGlass) {
                std::memset(tmpBits, 0, static_cast<size_t>(winW) * static_cast<size_t>(winH) * 4);
                auto savedActions = g_notch.actions;
                g_suppressChrome = true;
                RenderNotch(tmpDC, w, h, offsetX);
                g_suppressChrome = false;
                g_notch.actions = savedActions;
                src = static_cast<BYTE*>(tmpBits);
            }
            BYTE* dst = static_cast<BYTE*>(g_notch.dibBits);
            int radius = 8;
            int gw = glassCluster.right - glassCluster.left;
            int gh = glassCluster.bottom - glassCluster.top;
            std::vector<BYTE> blurA(static_cast<size_t>(gw) * gh * 4);
            std::vector<BYTE> blurB(static_cast<size_t>(gw) * gh * 4);
            auto srcPx = [&](int sx, int sy) -> const BYTE* {
                if (sx < 0) sx = 0;
                if (sy < 0) sy = 0;
                if (sx >= winW) sx = winW - 1;
                if (sy >= winH) sy = winH - 1;
                return src + static_cast<size_t>(sy) * winW * 4 + static_cast<size_t>(sx) * 4;
            };
            for (int yy = 0; yy < gh; ++yy) {
                for (int xx = 0; xx < gw; ++xx) {
                    int sr = 0, sg = 0, sb = 0;
                    for (int t = -radius; t <= radius; ++t) {
                        const BYTE* p = srcPx(offsetX + glassCluster.left + xx + t,
                                              glassCluster.top + yy);
                        sr += p[2]; sg += p[1]; sb += p[0];
                    }
                    int cnt = radius * 2 + 1;
                    BYTE* o = &blurA[(static_cast<size_t>(yy) * gw + xx) * 4];
                    o[0] = static_cast<BYTE>(sb / cnt);
                    o[1] = static_cast<BYTE>(sg / cnt);
                    o[2] = static_cast<BYTE>(sr / cnt);
                    o[3] = 255;
                }
            }
            for (int yy = 0; yy < gh; ++yy) {
                for (int xx = 0; xx < gw; ++xx) {
                    int sr = 0, sg = 0, sb = 0;
                    for (int t = -radius; t <= radius; ++t) {
                        int sy = yy + t;
                        if (sy < 0) sy = 0;
                        if (sy >= gh) sy = gh - 1;
                        const BYTE* p = &blurA[(static_cast<size_t>(sy) * gw + xx) * 4];
                        sr += p[2]; sg += p[1]; sb += p[0];
                    }
                    int cnt = radius * 2 + 1;
                    BYTE* o = &blurB[(static_cast<size_t>(yy) * gw + xx) * 4];
                    o[0] = static_cast<BYTE>(sb / cnt);
                    o[1] = static_cast<BYTE>(sg / cnt);
                    o[2] = static_cast<BYTE>(sr / cnt);
                    o[3] = 255;
                }
            }
            // Antialiased capsule coverage (signed distance to the pill
            // edge) instead of a hard in/out circle test: the hard mask
            // stair-stepped the frosted pill's outline at the curved ends.
            double capRad = (glassCluster.bottom - glassCluster.top) / 2.0;
            double capL = glassCluster.left + capRad;
            double capR = glassCluster.right - capRad;
            double capCY = (glassCluster.top + glassCluster.bottom) / 2.0;
            auto coverage = [&](int px, int py) {
                double qx = std::min(std::max(px + 0.5, capL), capR);
                double dx = px + 0.5 - qx;
                double dy = py + 0.5 - capCY;
                double sd = std::sqrt(dx * dx + dy * dy) - capRad;
                return std::clamp(0.5 - sd, 0.0, 1.0);
            };
            for (int yy = 0; yy < gh; ++yy) {
                int py = glassCluster.top + yy;
                if (py >= h) break;
                for (int xx = 0; xx < gw; ++xx) {
                    int px2 = glassCluster.left + xx;
                    if (px2 >= w) continue;
                    double cov = coverage(px2, py);
                    if (cov <= 0.0) continue;
                    const BYTE* b = &blurB[(static_cast<size_t>(yy) * gw + xx) * 4];
                    BYTE* o = dst + static_cast<size_t>(py) * winW * 4 +
                              static_cast<size_t>(offsetX + px2) * 4;
                    double gr = b[0] * 0.78 + 215 * 0.22;
                    double gg = b[1] * 0.78 + 222 * 0.22;
                    double gb = b[2] * 0.78 + 235 * 0.22;
                    o[0] = static_cast<BYTE>(o[0] * (1.0 - cov) + gr * cov);
                    o[1] = static_cast<BYTE>(o[1] * (1.0 - cov) + gg * cov);
                    o[2] = static_cast<BYTE>(o[2] * (1.0 - cov) + gb * cov);
                    o[3] = static_cast<BYTE>(o[3] * (1.0 - cov) + 255.0 * cov);
                }
            }
            // Redraw the cluster icons sharp on top of the frosted glass.
            static const int kScreens[3] = {SCR_HOME, SCR_CLIP, SCR_TIMER};
            int btnW2 = S(22), btnH2 = S(22), gap2 = S(5);
            for (int i = 0; i < 3; ++i) {
                int bx = offsetX + S(18) + S(2) + i * (btnW2 + gap2);
                RECT btn{bx, S(5), bx + btnW2, S(5) + btnH2};
                bool act = g_notch.screen == kScreens[i];
                bool hot = false;
                int hi = g_notch.hoverAction;
                if (hi >= 0 && hi < static_cast<int>(g_notch.actions.size())) {
                    RECT ar = g_notch.actions[static_cast<size_t>(hi)].rect;
                    ar.left += offsetX;
                    ar.right += offsetX;
                    hot = EqualRect(&ar, &btn) == TRUE;
                }
                if (hot && !act) {
                    theme::FillRound(g_notch.dibDC, btn, S(9), RGB(0x40, 0x40, 0x46));
                }
                DrawNavIcon(g_notch.dibDC, btn, kScreens[i], act, true);
            }
        }
    }


    // UpdateLayeredWindow wants premultiplied alpha (pill region only).
    BYTE* bits = static_cast<BYTE*>(g_notch.dibBits);
    int stride = winW * 4;
    for (int yy = 0; yy < h; ++yy) {
        BYTE* row = bits + static_cast<size_t>(yy) * static_cast<size_t>(stride);
        for (int xx = offsetX; xx < offsetX + w; ++xx) {
            BYTE* px = row + static_cast<size_t>(xx) * 4;
            BYTE a = px[3];
            if (a == 0) {
                px[0] = px[1] = px[2] = 0;
            } else if (a < 255) {
                px[0] = static_cast<BYTE>(px[0] * a / 255);
                px[1] = static_cast<BYTE>(px[1] * a / 255);
                px[2] = static_cast<BYTE>(px[2] * a / 255);
            }
        }
    }

    RECT monitor = MonitorRect();
    int monW = monitor.right - monitor.left;
    int centerX = monitor.left + static_cast<int>(std::lround(g_notch.posFrac * monW));
    int x = centerX - winW / 2;
    if (x < monitor.left) x = monitor.left;
    if (x + winW > monitor.right) x = monitor.right - winW;
    if (x < monitor.left) x = monitor.left;

    // Hit area follows the pill shape inside the constant-size window;
    // the visible shape comes from the layered alpha. Only rebuild the
    // region when the pill size actually changed, and never request a
    // redraw for it (FALSE): requesting one made WM_PAINT present the
    // same frame a second time on top of the layered present above,
    // doubling per-frame render cost during morphs.
    if (w != g_notch.regionW || h != g_notch.regionH) {
        HRGN region = ShapeRegion(w, h, TopRadiusFor(w, h), RadiusFor(static_cast<double>(w), h), 3);
        if (region) {
            OffsetRgn(region, offsetX, 0);
            SetWindowRgn(hwnd, region, FALSE);
            g_notch.regionW = w;
            g_notch.regionH = h;
        }
    }

    g_notch.presentW = w;
    g_notch.presentH = h;
    POINT dst{x, monitor.top};
    SIZE size{winW, winH};
    POINT src{0, 0};
    BLENDFUNCTION blend{};
    blend.BlendOp = AC_SRC_OVER;
    blend.SourceConstantAlpha = 255;
    blend.AlphaFormat = AC_SRC_ALPHA;
    UpdateLayeredWindow(hwnd, nullptr, &dst, &size, g_notch.dibDC, &src, 0, &blend, ULW_ALPHA);
}

void PaintNotch(HWND hwnd) {
    PAINTSTRUCT ps{};
    BeginPaint(hwnd, &ps);
    int w = static_cast<int>(std::lround(g_notch.curW));
    int h = static_cast<int>(std::lround(g_notch.curH));
    // While morphing, the animation tick presents each new size directly;
    // the per-tick invalidate at the end of OnAnimTick would otherwise
    // make WM_PAINT re-render the identical frame a second time (same
    // rounded size = same picture), doubling frame cost and dropping
    // ticks. Content changes land on the next size-change present, or
    // the settle present, moments later.
    bool duplicate = g_notch.animating && w == g_notch.presentW && h == g_notch.presentH;
    if (!duplicate) PresentFrame(w, h);
    EndPaint(hwnd, &ps);
}

double ProgressFracFromPoint(POINT point) {
    if (g_notch.dibW > 0) {
        point.x -= (g_notch.dibW - static_cast<int>(std::lround(g_notch.curW))) / 2;
    }
    int width = g_notch.progressRect.right - g_notch.progressRect.left;
    if (width <= 0) return 0.0;
    double frac = static_cast<double>(point.x - g_notch.progressRect.left) /
                  static_cast<double>(width);
    if (frac < 0.0) frac = 0.0;
    if (frac > 1.0) frac = 1.0;
    return frac;
}

// Pill-relative hit test over the actions registered by the last paint.
int HitTestActionIndex(POINT point) {
    if (g_notch.dibW > 0) {
        point.x -= (g_notch.dibW - static_cast<int>(std::lround(g_notch.curW))) / 2;
    }
    if (!g_notch.expanded) return -1;
    for (int i = static_cast<int>(g_notch.actions.size()) - 1; i >= 0; --i) {
        RECT r = g_notch.actions[static_cast<size_t>(i)].rect;
        if (g_notch.actions[static_cast<size_t>(i)].kind == A_Tab) InflateRect(&r, S(2), S(3));
        if (PtInRect(&r, point)) return i;
    }
    return -1;
}

Hit HitTest(POINT point) {
    if (!g_notch.expanded) return Hit::Body;
    int idx = HitTestActionIndex(point);
    if (idx < 0) return Hit::Body;
    int kind = g_notch.actions[static_cast<size_t>(idx)].kind;
    switch (kind) {
    case A_Progress: return Hit::Progress;
    case A_Play: return Hit::PlayPause;
    default: return Hit::None;
    }
}


#if defined(_MSC_VER)
winrt::fire_and_forget SendMediaCommandAsync(int command) {
    try {
        if (g_session) {
            switch (command) {
            case 0:
                co_await g_session.TrySkipPreviousAsync();
                break;
            case 1:
                co_await g_session.TryTogglePlayPauseAsync();
                break;
            case 2:
                co_await g_session.TrySkipNextAsync();
                break;
            default:
                break;
            }
        }
    } catch (...) {
    }
    if (g_notch.hwnd) PostMessageW(g_notch.hwnd, kNotchRefresh, 0, 0);
}

winrt::fire_and_forget SendSeekAsync(std::int64_t ticks) {
    try {
        if (g_session) {
            co_await g_session.TryChangePlaybackPositionAsync(ticks);
        }
    } catch (...) {
    }
    if (g_notch.hwnd) PostMessageW(g_notch.hwnd, kNotchRefresh, 0, 0);
}

std::wstring FromHString(const winrt::hstring& value) {
    return std::wstring(value.c_str(), value.size());
}

std::wstring FriendlyApp(const std::wstring& raw) {
    auto contains = [&](const wchar_t* needle) {
        return raw.find(needle) != std::wstring::npos;
    };
    if (contains(L"Spotify")) return L"Spotify";
    if (contains(L"Chrome")) return L"Chrome";
    if (contains(L"Edge")) return L"Microsoft Edge";
    if (contains(L"Firefox")) return L"Firefox";
    if (contains(L"Windows.Media")) return L"Media Player";
    if (contains(L"Music")) return L"Music";
    return raw;
}

winrt::fire_and_forget RefreshMusicAsync() {
    if (g_notch.refreshing) {
        // Watchdog: a wedged SMTC broker can hang RequestAsync forever;
        // abandon the stuck refresh so polling can resume later.
        if (GetTickCount64() - g_notch.refreshStartedTick < 6000) co_return;
    }
    g_notch.refreshing = true;
    g_notch.refreshStartedTick = GetTickCount64();
    try {
        if (!g_manager) g_manager = co_await SessionManager::RequestAsync();
        auto manager = g_manager;
        Session session{nullptr};
        {
            // Score every session instead of trusting GetCurrentSession():
            // the "current" session is often an empty/stopped browser or
            // system session while Spotify is actually playing elsewhere.
            Session current = manager.GetCurrentSession();
            auto sessions = manager.GetSessions();
            int bestScore = -1;
            for (uint32_t i = 0; i < sessions.Size(); ++i) {
                Session candidate = sessions.GetAt(i);
                auto status = candidate.GetPlaybackInfo().PlaybackStatus();
                int score = 0;
                if (status == PlaybackStatus::Playing) score = 300;
                else if (status == PlaybackStatus::Changing) score = 200;
                else if (status == PlaybackStatus::Paused) score = 100;
                if (current && candidate == current) score += 10;
                if (score > 0) {
                    try {
                        auto props = co_await candidate.TryGetMediaPropertiesAsync();
                        if (!props.Title().empty()) score += 1000;
                    } catch (...) {
                    }
                }
                if (score > bestScore) {
                    bestScore = score;
                    session = candidate;
                }
            }
            if (!session) session = current;
        }

        MusicState next;
        if (session) {
            auto props = co_await session.TryGetMediaPropertiesAsync();
            next.title = FromHString(props.Title());
            next.artist = FromHString(props.Artist());
            next.app = FriendlyApp(FromHString(session.SourceAppUserModelId()));

            auto playback = session.GetPlaybackInfo();
            next.playing = playback.PlaybackStatus() == PlaybackStatus::Playing;
            next.hasSession = playback.PlaybackStatus() != PlaybackStatus::Stopped;

            auto timeline = session.GetTimelineProperties();
            std::int64_t start = timeline.StartTime().count();
            std::int64_t end = timeline.EndTime().count();
            std::int64_t position = timeline.Position().count();
            next.durationTicks = end > start ? end - start : 0;
            next.basePosTicks = position > start ? position - start : 0;
            if (next.basePosTicks < 0) next.basePosTicks = 0;
            next.baseTick = GetTickCount64();

            if (!next.title.empty()) {
                try {
                    auto thumb = props.Thumbnail();
                    if (thumb) {
                        auto stream = co_await thumb.OpenReadAsync();
                        uint64_t size = stream.Size();
                        if (size > 0 && size <= 4 * 1024 * 1024) {
                            winrt::Windows::Storage::Streams::DataReader reader(stream);
                            co_await reader.LoadAsync(static_cast<uint32_t>(size));
                            std::vector<BYTE> bytes(static_cast<size_t>(size));
                            reader.ReadBytes(bytes);
                            if (bytes != g_notch.music.artBytes) {
                                next.artBytes = std::move(bytes);
                            } else {
                                next.artBytes = g_notch.music.artBytes;
                            }
                        }
                    }
                } catch (...) {
                }
            }
            g_session = session;
        } else {
            g_session = nullptr;
        }

        bool trackChanged = next.title != g_notch.music.title || next.artist != g_notch.music.artist;
        bool wasPlaying = g_notch.music.playing;
        bool artChanged = next.artBytes != g_notch.music.artBytes && !next.artBytes.empty();

        {
            // Playhead anchor. Healthy sessions report a ~1s-quantized
            // position: an alpha-beta filter (position + velocity) tracks
            // the ramp without lag or sawtooth snapping. But some sessions
            // (Chromium SMTC timelines) report a FROZEN position while
            // playing: easing/snapping toward it made the display count up
            // ~2s then jump back forever. Detect 3 non-advancing polls and
            // free-run at 1x from the last trusted anchor, re-syncing only
            // on a discontinuous jump (seek / catch-up), pause, or track
            // change.
            MusicState& music = g_notch.music;
            ULONGLONG nowTick = GetTickCount64();
            std::int64_t dtMs = music.dispTick
                                    ? static_cast<std::int64_t>(nowTick - music.dispTick)
                                    : 1000;
            if (dtMs < 0) dtMs = 0;
            if (dtMs > 10000) dtMs = 10000;
            std::int64_t predicted = music.dispPosTicks +
                static_cast<std::int64_t>(music.dispVelTicksPerMs * static_cast<double>(dtMs));
            if (predicted < 0) predicted = 0;
            if (music.dispDurationTicks > 0 && predicted > music.dispDurationTicks) {
                predicted = music.dispDurationTicks;
            }
            std::int64_t durationDiff = next.durationTicks - music.dispDurationTicks;
            bool snap = trackChanged || music.dispDurationTicks == 0 ||
                        durationDiff > 20000000 || durationDiff < -20000000;
            std::int64_t polledDelta = music.lastPolledPosTicks >= 0
                                           ? next.basePosTicks - music.lastPolledPosTicks
                                           : 0;
            if (snap) {
                music.dispPosTicks = next.basePosTicks;
                music.dispVelTicksPerMs = next.playing ? 10000.0 : 0.0;
                music.posStuck = false;
                music.stuckPolls = 0;
                music.zeroPosPolls = 0;
            } else if (music.posStuck) {
                if (polledDelta > 20000000 || polledDelta < -20000000) {
                    music.dispPosTicks = next.basePosTicks;
                    music.dispVelTicksPerMs = next.playing ? 10000.0 : 0.0;
                    music.posStuck = false;
                    music.stuckPolls = 0;
                    music.zeroPosPolls = 0;
                } else if (next.playing) {
                    music.dispPosTicks = predicted;
                    music.dispVelTicksPerMs = 10000.0;
                } else {
                    // Paused while stuck: freeze at the extrapolated pause
                    // point; the stale polled value must not drag it back.
                    music.dispPosTicks = predicted;
                    music.dispVelTicksPerMs = 0.0;
                }
            } else if (!next.playing) {
                // Paused, healthy session: polled position is stable truth.
                music.dispPosTicks = predicted + (next.basePosTicks - predicted) * 2 / 5;
                music.dispVelTicksPerMs = 0.0;
                music.stuckPolls = 0;
                music.zeroPosPolls = 0;
            } else {
                bool resumed = music.dispVelTicksPerMs < 1000.0;
                std::int64_t resid = next.basePosTicks - predicted;
                if (next.basePosTicks == 0 && predicted > 30000000) {
                    // Transient zero mid-transition vs seek-to-start:
                    // accept only when it persists across consecutive polls.
                    if (++music.zeroPosPolls >= 2) {
                        music.dispPosTicks = 0;
                        music.zeroPosPolls = 0;
                    } else {
                        music.dispPosTicks = predicted;
                    }
                } else if (resid > 40000000 || resid < -40000000) {
                    music.dispPosTicks = next.basePosTicks; // seek
                    music.zeroPosPolls = 0;
                } else {
                    music.zeroPosPolls = 0;
                    music.dispPosTicks = predicted + resid * 2 / 5;
                    if (dtMs > 0) {
                        music.dispVelTicksPerMs +=
                            (static_cast<double>(resid) / static_cast<double>(dtMs)) * 0.06;
                    }
                }
                if (resumed) music.dispVelTicksPerMs = 10000.0;
                if (music.dispVelTicksPerMs < 8000.0) music.dispVelTicksPerMs = 8000.0;
                if (music.dispVelTicksPerMs > 12000.0) music.dispVelTicksPerMs = 12000.0;
                // Stuck detection: polled position barely advancing while
                // several predicted seconds passed.
                if (music.lastPolledPosTicks >= 0 && polledDelta < dtMs * 2500) {
                    if (++music.stuckPolls >= 3) {
                        music.posStuck = true;
                        music.dispVelTicksPerMs = 10000.0;
                    }
                } else {
                    music.stuckPolls = 0;
                }
            }
            if (music.dispPosTicks < 0) music.dispPosTicks = 0;
            if (next.durationTicks > 0 && music.dispPosTicks > next.durationTicks) {
                music.dispPosTicks = next.durationTicks;
            }
            music.lastPolledPosTicks = next.basePosTicks;
            music.dispTick = nowTick;
            music.dispDurationTicks = next.durationTicks;
        }

        g_notch.music.hasSession = next.hasSession;
        g_notch.music.playing = next.playing;
        g_notch.music.title = std::move(next.title);
        g_notch.music.artist = std::move(next.artist);
        g_notch.music.app = std::move(next.app);
        g_notch.music.basePosTicks = next.basePosTicks;
        g_notch.music.durationTicks = next.durationTicks;
        g_notch.music.baseTick = next.baseTick;
        if (artChanged) {
            g_notch.music.artBytes = std::move(next.artBytes);
            if (g_notch.music.art) {
                delete g_notch.music.art;
                g_notch.music.art = nullptr;
            }
            IStream* stream = SHCreateMemStream(g_notch.music.artBytes.data(),
                                                static_cast<UINT>(g_notch.music.artBytes.size()));
            if (stream) {
                auto* bitmap = new Gdiplus::Bitmap(stream, FALSE);
                stream->Release();
                if (bitmap->GetLastStatus() == Gdiplus::Ok) {
                    g_notch.music.art = bitmap;
                } else {
                    delete bitmap;
                }
            }
            ComputeTintForArt();
        }
        if (!g_notch.music.hasSession || g_notch.music.title.empty()) {
            if (g_notch.music.art) {
                delete g_notch.music.art;
                g_notch.music.art = nullptr;
            }
            g_notch.music.artBytes.clear();
            g_notch.music.hasTint = false;
            g_notch.music.dispPosTicks = 0;
            g_notch.music.dispDurationTicks = 0;
            g_notch.music.dispTick = 0;
            g_notch.music.dispVelTicksPerMs = 0;
            g_notch.music.lastPolledPosTicks = -1;
            g_notch.music.stuckPolls = 0;
            g_notch.music.zeroPosPolls = 0;
            g_notch.music.posStuck = false;
        }

        if (g_notch.hwnd) {
            PostMessageW(g_notch.hwnd, kNotchRefresh,
                         trackChanged ? 1 : 0, wasPlaying ? 0 : 1);
        }
    } catch (...) {
        g_manager = nullptr;
        g_notch.refreshing = false;
        if (g_notch.hwnd) PostMessageW(g_notch.hwnd, kNotchRefresh, 0, 0);
        co_return;
    }
    g_notch.refreshing = false;
}
#else
void SendMediaCommandFallback(int command) {
    WORD vk = command == 0 ? VK_MEDIA_PREV_TRACK : command == 2 ? VK_MEDIA_NEXT_TRACK : VK_MEDIA_PLAY_PAUSE;
    INPUT input{};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = vk;
    SendInput(1, &input, sizeof(input));
    input.ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(1, &input, sizeof(input));
    if (g_notch.hwnd) PostMessageW(g_notch.hwnd, kNotchRefresh, 0, 0);
}
#endif

void SendMediaCommand(int command) {
#if defined(_MSC_VER)
    SendMediaCommandAsync(command);
#else
    SendMediaCommandFallback(command);
#endif
}

void SendSeek(std::int64_t ticks) {
#if defined(_MSC_VER)
    SendSeekAsync(ticks);
#else
    (void)ticks;
#endif
}

void RefreshMusic() {
#if defined(_MSC_VER)
    RefreshMusicAsync();
#endif
}

void OnAnimTick() {
    ULONGLONG now = GetTickCount64();

    // Stay above every other topmost window: re-assert z-order periodically
    // (other apps going topmost would otherwise stack above the island).
    static ULONGLONG lastTopmost = 0;
    if (now - lastTopmost >= 500) {
        lastTopmost = now;
        SetWindowPos(g_notch.hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOREDRAW);
    }

    // Proximity: expand only when the cursor is really on/near the pill
    // itself (not the big alloc window) and lingers there; collapse on leave.
    {
        POINT cursor{};
        GetCursorPos(&cursor);
        RECT windowRect{};
        GetWindowRect(g_notch.hwnd, &windowRect);
        int pillW = static_cast<int>(std::lround(g_notch.curW));
        int pillH = static_cast<int>(std::lround(g_notch.curH));
        int pillLeft = windowRect.left + ((windowRect.right - windowRect.left) - pillW) / 2;
        RECT nearRect{pillLeft, windowRect.top, pillLeft + pillW, windowRect.top + pillH};
        InflateRect(&nearRect, S(6), S(6));
        bool nearNow = PtInRect(&nearRect, cursor) != FALSE;
        if (nearNow && !g_notch.inside) {
            g_notch.inside = true;
            g_notch.dwellTick = now;
            g_notch.leaveTick = 0;
        } else if (nearNow && g_notch.inside) {
            // Passing through at speed: restart the dwell so a fly-by
            // across the pill doesn't count as aiming at it.
            int dx = cursor.x - g_notch.lastCursor.x;
            int dy = cursor.y - g_notch.lastCursor.y;
            if (dx * dx + dy * dy > S(5) * S(5)) {
                g_notch.dwellTick = now;
            }
        } else if (!nearNow && g_notch.inside) {
            g_notch.inside = false;
            g_notch.leaveTick = now;
            if (g_notch.hoverHit != Hit::None) g_notch.hoverHit = Hit::None;
        }
        if (nearNow) g_notch.lastInsideTick = now;
        g_notch.lastCursor = cursor;

        RECT monitor = MonitorRect();
        if (g_notch.monitorValid &&
            (monitor.left != g_notch.monitor.left || monitor.top != g_notch.monitor.top ||
             monitor.right != g_notch.monitor.right || monitor.bottom != g_notch.monitor.bottom)) {
            PositionNotch(g_notch.curW, g_notch.curH);
            SetWindowPos(g_notch.hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOREDRAW);
        }
    }

    if (g_notch.animating) {
        // Spring step toward the target. Integration uses real elapsed
        // time (QPC, sub-stepped to <=4ms), so a coalesced/late tick still
        // lands on the correct position instead of jumping by tick count,
        // and velocity carries into the next frame naturally.
        LONGLONG qnow = AnimNowQpc();
        LARGE_INTEGER qfr{};
        QueryPerformanceFrequency(&qfr);
        double dt = 0.016;
        if (g_notch.animLastQpc && qfr.QuadPart > 0) {
            dt = static_cast<double>(qnow - g_notch.animLastQpc) /
                 static_cast<double>(qfr.QuadPart);
        }
        g_notch.animLastQpc = qnow;
        if (dt < 0.0) dt = 0.0;
        if (dt > 0.1) dt = 0.1;
        const double omega = g_notch.springOmega;
        const double stiff = omega * omega;
        const double damp = 2.0 * g_notch.springZeta * omega;
        int steps = std::max(1, static_cast<int>(std::ceil(dt / 0.004)));
        double hStep = dt / steps;
        for (int i = 0; i < steps; ++i) {
            g_notch.velW += (stiff * (g_notch.toW - g_notch.curW) - damp * g_notch.velW) * hStep;
            g_notch.velH += (stiff * (g_notch.toH - g_notch.curH) - damp * g_notch.velH) * hStep;
            g_notch.curW += g_notch.velW * hStep;
            g_notch.curH += g_notch.velH * hStep;
        }
        bool settled = std::abs(g_notch.toW - g_notch.curW) < 0.75 &&
                       std::abs(g_notch.toH - g_notch.curH) < 0.75 &&
                       std::abs(g_notch.velW) < 40.0 && std::abs(g_notch.velH) < 40.0;
        if (settled) {
            g_notch.curW = g_notch.toW;
            g_notch.curH = g_notch.toH;
            g_notch.velW = g_notch.velH = 0;
            g_notch.animating = false;
            g_notch.animLastQpc = 0;
            PositionNotch(g_notch.curW, g_notch.curH);
            // A target change that arrived while settling still syncs now.
            RetargetToTarget();
        } else if (static_cast<int>(std::lround(g_notch.curW)) != g_notch.presentW ||
                   static_cast<int>(std::lround(g_notch.curH)) != g_notch.presentH) {
            // Skip presents that would redraw the identical rounded size.
            PositionNotch(g_notch.curW, g_notch.curH);
        }
    }

    if (!g_notch.expanded && g_notch.inside && now >= g_notch.dwellTick + 250) {
        Expand(false);
    }
    if (g_notch.expanded && g_notch.restCompact && !g_notch.inside && !g_notch.pinned &&
        g_notch.leaveTick && now >= g_notch.leaveTick + 180) {
        Collapse();
        g_notch.leaveTick = 0;
    }
    if (g_notch.expanded && g_notch.restCompact && !g_notch.pinned && !g_notch.inside &&
        g_notch.peekUntil && now >= g_notch.peekUntil) {
        g_notch.peekUntil = 0;
        Collapse();
    }

    // A pin from an incidental body click must not latch the island open
    // forever: unpin after the cursor has been away for a while.
    if (g_notch.expanded && g_notch.pinned && !g_notch.inside) {
        if (!g_notch.pinnedOutsideSince) {
            g_notch.pinnedOutsideSince = now;
        } else if (now >= g_notch.pinnedOutsideSince + 2500) {
            g_notch.pinned = false;
            g_notch.pinnedOutsideSince = 0;
            if (g_notch.restCompact) Collapse();
        }
    } else {
        g_notch.pinnedOutsideSince = 0;
    }

    // Watchdog: never stay expanded in compact-rest once the cursor has
    // been gone a while, even if a leave transition was missed.
    if (g_notch.expanded && g_notch.restCompact && !g_notch.pinned && !g_notch.inside &&
        !g_notch.dragging && !g_notch.scrubbing && !g_inputHwnd &&
        !g_notch.animating && g_notch.lastInsideTick &&
        now >= g_notch.lastInsideTick + 2500) {
        g_notch.peekUntil = 0;
        Collapse();
    }

    // Inline clipboard editing: commit when leaving the screen, and keep
    // repainting so the caret blinks.
    if (g_notch.clipEditSearch || g_notch.clipEditAdd) {
        if (g_notch.screen != SCR_CLIP) {
            EndClipEdit(true);
        } else if (g_notch.hwnd) {
            InvalidateRect(g_notch.hwnd, nullptr, FALSE);
        }
    }

    // Safety: if a mouse-up was missed (alt-tab, capture loss), don't let
    // press/scrub state latch forever.
    if ((g_notch.pressActive || g_notch.scrubbing) &&
        !(GetKeyState(VK_LBUTTON) & 0x8000)) {
        g_notch.pressActive = false;
        g_notch.pressAction = -1;
        g_notch.clipDrag = false;
        g_notch.dragging = false;
        g_notch.scrubbing = false;
        InvalidateRect(g_notch.hwnd, nullptr, FALSE);
    }

    if (g_notch.transitioning && now - g_notch.transStart >= 240) {
        g_notch.transitioning = false;
        RetargetToTarget();
    }


    // Countdown finishes.
    for (int i = static_cast<int>(g_notch.timers.size()) - 1; i >= 0; --i) {
        CountdownTimer& t = g_notch.timers[static_cast<size_t>(i)];
        if (t.state == 1 && CountdownRemainingMs(t) == 0) FinishTimerAt(i);
    }
    {
        int soonest = SoonestTimerIndex();
        std::wstring shown = soonest >= 0 ? FormatRemaining(TimerRemainingMs()) : L"";
        if (shown != g_notch.lastShownSecond) {
            g_notch.lastShownSecond = shown;
            if (!g_notch.expanded) RetargetCollapsed();
        }
    }

    // Pomodoro phase finish -> auto-start next phase.
    if (g_notch.focusRunning && FocusRemainingMs() == 0) {
        MessageBeep(MB_OK);
        if (g_notch.focusWork) {
            ++g_notch.focusSessions;
            g_notch.focusWork = false;
            g_notch.focusPausedMs = 5ULL * 60 * 1000;
            g_notch.focusDeadline = GetTickCount64() + g_notch.focusPausedMs;
        } else {
            g_notch.focusWork = true;
            g_notch.focusPausedMs = 25ULL * 60 * 1000;
            g_notch.focusDeadline = GetTickCount64() + g_notch.focusPausedMs;
        }
        g_notch.timerMode = 2;
        SwitchScreen(SCR_TIMER);
        if (!g_notch.expanded) Expand(false);
        g_notch.peekUntil = GetTickCount64() + 6000;
    }

    // Alarms (checked ~1x/sec via tick accumulations at 10ms... cheap enough).
    {
        static ULONGLONG lastAlarmCheck = 0;
        if (now - lastAlarmCheck >= 1000) {
            lastAlarmCheck = now;
            SYSTEMTIME st{};
            GetLocalTime(&st);
            ULONGLONG dayKey = static_cast<ULONGLONG>(st.wYear) * 10000ULL +
                               static_cast<ULONGLONG>(st.wMonth) * 100ULL + st.wDay;
            for (int i = 0; i < static_cast<int>(g_notch.alarms.size()); ++i) {
                AlarmItem& a = g_notch.alarms[static_cast<size_t>(i)];
                if (!a.enabled || a.lastFiredKey == dayKey) continue;
                if (st.wHour == a.hour && st.wMinute == a.minute) {
                    a.lastFiredKey = dayKey;
                    g_notch.ringingAlarm = i;
                    g_notch.timerMode = 3;
                    SwitchScreen(SCR_TIMER);
                    if (!g_notch.expanded) Expand(false);
                    g_notch.peekUntil = GetTickCount64() + 30000;
                    MessageBeep(MB_OK);
                }
            }
        }
        if (g_notch.ringingAlarm >= 0 && now - g_notch.lastRingBeep >= 2000) {
            g_notch.lastRingBeep = now;
            MessageBeep(MB_OK);
        }
    }

    // Hide for fullscreen games/films.
    {
        static ULONGLONG lastFsCheck = 0;
        if (now - lastFsCheck >= 500) {
            lastFsCheck = now;
            bool fs = false;
            if (g_notch.hwnd && !g_notch.userHidden) {
                HWND fg = GetForegroundWindow();
                if (fg && fg != g_notch.hwnd && fg != g_notch.appWindow) {
                    RECT wr{};
                    if (GetWindowRect(fg, &wr)) {
                        RECT mon = MonitorRect();
                        wchar_t cls[128]{};
                        GetClassNameW(fg, cls, 128);
                        bool shellCls = wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
                                        wcscmp(cls, L"Shell_TrayWnd") == 0;
                        if (!shellCls && wr.left <= mon.left && wr.top <= mon.top &&
                            wr.right >= mon.right && wr.bottom >= mon.bottom) {
                            fs = true;
                        }
                    }
                }
            }
            if (fs && !g_notch.fsHidden) {
                g_notch.fsHidden = true;
                ShowWindow(g_notch.hwnd, SW_HIDE);
            } else if (!fs && g_notch.fsHidden) {
                g_notch.fsHidden = false;
                if (!g_notch.userHidden) {
                    ShowWindow(g_notch.hwnd, SW_SHOWNOACTIVATE);
                    PositionNotch(g_notch.curW, g_notch.curH);
                    // A layered window shown without a fresh present stays
                    // empty until something invalidates it; repaint right away
                    // so the island is visible the moment fullscreen ends.
                    InvalidateRect(g_notch.hwnd, nullptr, FALSE);
                }
            }
        }
    }
    if (g_notch.userHidden || g_notch.fsHidden) return;

    bool needsPaint =
                      g_notch.animating || g_notch.transitioning ||
                      (g_notch.expanded && g_notch.music.hasSession && g_notch.music.playing) ||
                      (g_notch.expanded && g_notch.screen == SCR_TIMER &&
                       (SoonestTimerIndex() >= 0 || g_notch.swRunning || g_notch.focusRunning ||
                        g_notch.ringingAlarm >= 0)) ||
                      (!g_notch.expanded && g_notch.music.playing &&
                       g_notch.music.hasSession && !g_notch.music.title.empty()) ||
                      (!g_notch.expanded && SoonestTimerIndex() >= 0) ||
                      (!g_notch.expanded && GetTickCount64() < g_notch.clipToastUntil) ||
                      (!g_notch.expanded && (g_notch.focusRunning || g_notch.swRunning));
    if (needsPaint) InvalidateRect(g_notch.hwnd, nullptr, FALSE);
}

std::wstring g_ownClipText;
std::wstring g_ownClipPath; // image path / first file path we copied ourselves
ULONGLONG g_ownClipTick = 0;

bool CopyTextToClipboard(const std::wstring& text) {
    g_ownClipText = text;
    g_ownClipTick = GetTickCount64();
    if (!OpenClipboard(g_notch.hwnd)) return false;
    EmptyClipboard();
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, (text.size() + 1) * sizeof(wchar_t));
    bool ok = false;
    if (mem) {
        memcpy(GlobalLock(mem), text.c_str(), (text.size() + 1) * sizeof(wchar_t));
        GlobalUnlock(mem);
        ok = SetClipboardData(CF_UNICODETEXT, mem) != nullptr;
        if (!ok) GlobalFree(mem);
    }
    CloseClipboard();
    return ok;
}

bool CopyImageFileToClipboard(const std::wstring& path) {
    g_ownClipPath = path;
    g_ownClipTick = GetTickCount64();
    Gdiplus::Bitmap bmp(path.c_str());
    if (bmp.GetLastStatus() != Gdiplus::Ok) return false;
    HBITMAP hbitmap = nullptr;
    if (bmp.GetHBITMAP(Gdiplus::Color(255, 255, 255, 255), &hbitmap) != Gdiplus::Ok || !hbitmap) return false;
    if (!OpenClipboard(g_notch.hwnd)) {
        DeleteObject(hbitmap);
        return false;
    }
    EmptyClipboard();
    bool ok = SetClipboardData(CF_BITMAP, hbitmap) != nullptr;
    if (!ok) DeleteObject(hbitmap);
    CloseClipboard();
    return ok;
}

bool CopyFilesToClipboard(const std::vector<std::wstring>& paths) {
    g_ownClipPath = paths.empty() ? L"" : paths[0];
    g_ownClipTick = GetTickCount64();
    size_t total = sizeof(DROPFILES);
    for (auto& p : paths) total += (p.size() + 1) * sizeof(wchar_t);
    total += sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, total);
    if (!mem) return false;
    DROPFILES* drop = static_cast<DROPFILES*>(GlobalLock(mem));
    drop->pFiles = sizeof(DROPFILES);
    drop->pt.x = 0;
    drop->pt.y = 0;
    drop->fNC = FALSE;
    drop->fWide = TRUE;
    wchar_t* dst = reinterpret_cast<wchar_t*>(reinterpret_cast<BYTE*>(drop) + sizeof(DROPFILES));
    for (auto& p : paths) {
        memcpy(dst, p.c_str(), (p.size() + 1) * sizeof(wchar_t));
        dst += p.size() + 1;
    }
    *dst = L'\0';
    GlobalUnlock(mem);
    if (!OpenClipboard(g_notch.hwnd)) {
        GlobalFree(mem);
        return false;
    }
    EmptyClipboard();
    bool ok = SetClipboardData(CF_HDROP, mem) != nullptr;
    if (!ok) GlobalFree(mem);
    CloseClipboard();
    return ok;
}

// Finds an "H:MM" token; returns its span.
bool FindClockToken(const std::wstring& text, size_t* posOut, int* hourOut, int* minOut, size_t* lenOut) {
    for (size_t i = 0; i + 2 < text.size(); ++i) {
        if (!iswdigit(text[i])) continue;
        size_t j = i;
        while (j < text.size() && iswdigit(text[j])) ++j;
        if (j >= text.size() || text[j] != L':') continue;
        size_t k = j + 1;
        if (k + 1 >= text.size() || !iswdigit(text[k]) || !iswdigit(text[k + 1])) continue;
        int h = _wtoi(text.substr(i, j - i).c_str());
        int m = _wtoi(text.substr(k, 2).c_str());
        if (h > 23 || m > 59) continue;
        *posOut = i;
        *hourOut = h;
        *minOut = m;
        *lenOut = (k + 2) - i;
        return true;
    }
    return false;
}

void HandleInputDone(int kind, const std::wstring& rawText) {
    std::wstring text = Trim(rawText);
    if (text.empty()) return;
    switch (kind) {
    case IN_ALARM: {
        size_t pos = 0, len = 0;
        int h = 0, m = 0;
        if (FindClockToken(text, &pos, &h, &m, &len)) {
            AlarmItem a;
            a.hour = h;
            a.minute = m;
            a.enabled = true;
            g_notch.alarms.push_back(a);
            std::sort(g_notch.alarms.begin(), g_notch.alarms.end(), [](const AlarmItem& x, const AlarmItem& y) {
                return x.hour * 60 + x.minute < y.hour * 60 + y.minute;
            });
        }
        break;
    }
    case IN_TIMER_CUSTOM: {
        size_t pos = 0, len = 0;
        int h = 0, m = 0;
        if (FindClockToken(text, &pos, &h, &m, &len)) {
            StartCustomTimerMs((static_cast<ULONGLONG>(h) * 60 + m) * 60000ULL);
        } else {
            ULONGLONG value = 0;
            ULONGLONG mult = 60000ULL;
            std::wstring lower = Lower(text);
            if (lower.find(L'h') != std::wstring::npos) mult = 3600000ULL;
            else if (lower.find(L's') != std::wstring::npos) mult = 1000ULL;
            value = _wtoi(text.c_str());
            if (value > 0) StartCustomTimerMs(value * mult);
        }
        break;
    }
    default:
        break;
    }
    SaveNotchData();
    if (g_notch.hwnd) InvalidateRect(g_notch.hwnd, nullptr, FALSE);
}

int GetEncoderClsid(const wchar_t* mime, CLSID* clsid) {
    UINT count = 0, size = 0;
    if (Gdiplus::GetImageEncodersSize(&count, &size) != Gdiplus::Ok || size == 0) return -1;
    std::vector<BYTE> buffer(size);
    Gdiplus::ImageCodecInfo* info = reinterpret_cast<Gdiplus::ImageCodecInfo*>(buffer.data());
    if (Gdiplus::GetImageEncoders(count, size, info) != Gdiplus::Ok) return -1;
    for (UINT i = 0; i < count; ++i) {
        if (wcscmp(info[i].MimeType, mime) == 0) {
            *clsid = info[i].Clsid;
            return static_cast<int>(i);
        }
    }
    return -1;
}



void BodyToggle() {
    if (!g_notch.expanded) {
        Expand(true);
    } else {
        // One click always settles to compact-rest (no pin latch to undo).
        g_notch.restCompact = true;
        g_notch.pinned = false;
        g_notch.pinnedOutsideSince = 0;
        Collapse();
    }
}

void HandleAction(int index) {
    if (index < 0 || index >= static_cast<int>(g_notch.actions.size())) return;
    ActionRect a = g_notch.actions[static_cast<size_t>(index)];
    switch (a.kind) {
    case A_Tab:
        SwitchScreen(a.param);
        return;
    case A_Prev: SendMediaCommand(0); return;
    case A_Play: SendMediaCommand(1); return;
    case A_Next: SendMediaCommand(2); return;
    case A_OpenMain:
        if (g_notch.appWindow) PostMessageW(g_notch.appWindow, WM_APP_SHOW, 0, 0);
        return;
    case A_ClipFilter:
        g_notch.clipFilter = a.param;
        g_notch.clipScroll = 0;
        g_notch.clipPreview = -1;
        break;
    case A_ClipSearch:
        StartClipSearchEdit();
        return;
    case A_ClipSearchClear:
        g_notch.clipSearch.clear();
        g_notch.clipScroll = 0;
        g_notch.clipPreview = -1;
        break;
    case A_ClipAddText:
        StartClipAddEdit();
        return;
    case A_ClipAddSave:
        EndClipEdit(true);
        return;
    case A_ClipAddCancel:
        EndClipEdit(false);
        return;
    case A_ClipAddField:
        return;
    case A_ModeTab:
        g_notch.timerMode = a.param;
        SwitchScreen(SCR_TIMER);
        break;
    case A_TimerChip: {
        static const int kMinutes[5] = {1, 5, 10, 15, 30};
        if (a.param >= 0 && a.param < 5) StartTimerMinutes(kMinutes[a.param]);
        return;
    }
    case A_TimerPause: {
        if (a.param < 0 || a.param >= static_cast<int>(g_notch.timers.size())) return;
        CountdownTimer& t = g_notch.timers[static_cast<size_t>(a.param)];
        if (t.state == 1) {
            t.remainingPaused = CountdownRemainingMs(t);
            t.state = 2;
        } else if (t.state == 2) {
            t.deadline = GetTickCount64() + t.remainingPaused;
            t.state = 1;
        }
        break;
    }
    case A_TimerCancel:
        if (a.param >= 0 && a.param < static_cast<int>(g_notch.timers.size()))
            g_notch.timers.erase(g_notch.timers.begin() + a.param);
        break;
    case A_TimerDismiss:
        if (a.param >= 0 && a.param < static_cast<int>(g_notch.timers.size()))
            g_notch.timers.erase(g_notch.timers.begin() + a.param);
        break;
    case A_SWToggle:
        if (g_notch.swRunning) {
            g_notch.swPausedMs = StopwatchElapsedMs();
            g_notch.swRunning = false;
        } else {
            g_notch.swStartTick = GetTickCount64();
            g_notch.swRunning = true;
        }
        break;
    case A_SWReset:
        g_notch.swRunning = false;
        g_notch.swPausedMs = 0;
        break;
    case A_FocusToggle:
        if (g_notch.focusRunning) {
            g_notch.focusPausedMs = FocusRemainingMs();
            g_notch.focusRunning = false;
        } else {
            if (g_notch.focusPausedMs == 0) {
                g_notch.focusPausedMs = g_notch.focusWork ? 25ULL * 60 * 1000 : 5ULL * 60 * 1000;
            }
            g_notch.focusDeadline = GetTickCount64() + g_notch.focusPausedMs;
            g_notch.focusRunning = true;
        }
        break;
    case A_FocusReset:
        g_notch.focusRunning = false;
        g_notch.focusWork = true;
        g_notch.focusPausedMs = 0;
        break;
    case A_AlarmAdd:
        if (a.param == 5) {
            ShowNotchInput(IN_TIMER_CUSTOM, L"Duration in minutes, like 20 — or 90s, or 1:30", L"");
        } else {
            ShowNotchInput(IN_ALARM, L"Alarm time, like 07:30", L"");
        }
        return;
    case A_AlarmToggle:
        if (a.param >= 0 && a.param < static_cast<int>(g_notch.alarms.size())) {
            g_notch.alarms[static_cast<size_t>(a.param)].enabled =
                !g_notch.alarms[static_cast<size_t>(a.param)].enabled;
            SaveNotchData();
        }
        break;
    case A_AlarmDel:
        if (a.param >= 0 && a.param < static_cast<int>(g_notch.alarms.size())) {
            if (g_notch.ringingAlarm == a.param) g_notch.ringingAlarm = -1;
            g_notch.alarms.erase(g_notch.alarms.begin() + a.param);
            if (g_notch.ringingAlarm > a.param) --g_notch.ringingAlarm;
            SaveNotchData();
        }
        break;
    case A_AlarmDismiss:
        g_notch.ringingAlarm = -1;
        break;
    case A_AlarmSnooze:
        g_notch.ringingAlarm = -1;
        StartCustomTimerMs(5ULL * 60 * 1000);
        g_notch.timerMode = 0;
        break;
    case A_ClipCopy: {
        if (a.param < 0 || a.param >= static_cast<int>(g_notch.clips.size())) return;
        g_notch.clipPreview = a.param;
        ClipItem& c = g_notch.clips[static_cast<size_t>(a.param)];
        if (c.kind == 1) CopyImageFileToClipboard(c.text);
        else if (c.kind == 2) CopyFilesToClipboard({c.text});
        else CopyTextToClipboard(c.text);
        return;
    }
    case A_ClipPin:
        if (a.param >= 0 && a.param < static_cast<int>(g_notch.clips.size())) {
            g_notch.clips[static_cast<size_t>(a.param)].pinned =
                !g_notch.clips[static_cast<size_t>(a.param)].pinned;
            SaveNotchData();
        }
        break;
    case A_ClipDel:
        if (a.param >= 0 && a.param < static_cast<int>(g_notch.clips.size())) {
            g_notch.clips.erase(g_notch.clips.begin() + a.param);
            g_notch.clipPreview = -1;
            SaveNotchData();
        }
        break;
    case A_ClipClear: {
        std::vector<ClipItem> kept;
        for (auto& c : g_notch.clips) if (c.pinned) kept.push_back(c);
        g_notch.clips = std::move(kept);
        g_notch.clipScroll = 0;
        g_notch.clipPreview = -1;
        SaveNotchData();
        break;
    }
    default:
        break;
    }
    if (g_notch.hwnd) InvalidateRect(g_notch.hwnd, nullptr, FALSE);
}

void HandleClick(Hit hit) {
    if (hit == Hit::Body) BodyToggle();
}


LRESULT CALLBACK NotchProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_CREATE: {
        g_notch.hwnd = hwnd;
        LoadNotchData();
        g_notch.serif = MakeLocalFont(hwnd, L"Calibri", 15, FW_NORMAL);
        g_notch.calmBody = MakeLocalFont(hwnd, L"Calibri", 11, FW_NORMAL);
        g_notch.calmBodyBold = MakeLocalFont(hwnd, L"Calibri", 11, FW_SEMIBOLD);
        g_notch.calmMeta = MakeLocalFont(hwnd, L"Calibri", 10, FW_NORMAL);
        g_notch.calmMetaBold = MakeLocalFont(hwnd, L"Calibri", 10, FW_SEMIBOLD);
        SizeWH size = CollapsedSize();
        g_notch.curW = size.w;
        g_notch.curH = size.h;
        g_notch.toW = size.w;
        g_notch.toH = size.h;
        timeBeginPeriod(1);
        SetTimer(hwnd, kAnimTimer, 10, nullptr);
        SetTimer(hwnd, kPollTimer, 1000, nullptr);
        AddClipboardFormatListener(hwnd);
        RefreshMusic();
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT:
        PaintNotch(hwnd);
        return 0;

    case WM_PRINTCLIENT: {
        RECT rc{};
        GetClientRect(hwnd, &rc);
        RenderNotch(reinterpret_cast<HDC>(wParam), rc.right, rc.bottom);
        return TRUE;
    }

    case WM_TIMER:
        if (wParam == kAnimTimer) {
            OnAnimTick();
        } else if (wParam == kPollTimer) {
            RefreshMusic();
        }
        return 0;

    case kNotchRefresh: {
        // Track changes / resuming playback only update the compact pill
        // (bars + title); they must not expand the island on their own.
        InvalidateRect(hwnd, nullptr, FALSE);
        if (!g_notch.expanded) {
            RetargetCollapsed();
        }
        return 0;
    }

    case WM_MOUSEMOVE: {
        // Proximity (inside/leave) is polled from the cursor position in
        // OnAnimTick; mouse messages drive hover highlighting and dragging.
        POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        TRACKMOUSEEVENT track{};
        track.cbSize = sizeof(track);
        track.dwFlags = TME_LEAVE;
        track.hwndTrack = hwnd;
        TrackMouseEvent(&track);
        Hit hit = HitTest(point);
        int aidx = HitTestActionIndex(point);
        if (aidx != g_notch.hoverAction) {
            g_notch.hoverAction = aidx;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        if (hit != g_notch.hoverHit) {
            g_notch.hoverHit = hit;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        if (g_notch.clipDrag && g_notch.pressActive) {
            RECT tr{};
            bool found = false;
            for (auto& a : g_notch.actions) {
                if (a.kind == A_ClipScrollTrack) {
                    tr = a.rect;
                    found = true;
                    break;
                }
            }
            if (found) {
                double frac = 0.0;
                if (tr.right - tr.left > tr.bottom - tr.top) {
                    frac = tr.right > tr.left
                               ? static_cast<double>(point.x - tr.left) /
                                     static_cast<double>(tr.right - tr.left)
                               : 0.0;
                } else if (tr.bottom > tr.top) {
                    frac = static_cast<double>(point.y - tr.top) /
                           static_cast<double>(tr.bottom - tr.top);
                }
                if (frac < 0.0) frac = 0.0;
                if (frac > 1.0) frac = 1.0;
                g_notch.clipScroll = static_cast<int>(frac * g_notch.clipMaxScroll + 0.5);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        if (g_notch.scrubbing) {
            g_notch.scrubFrac = ProgressFracFromPoint(point);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (g_notch.pressActive && g_notch.pressHit == Hit::Body) {
            POINT cursor{};
            GetCursorPos(&cursor);
            int dx = cursor.x - g_notch.dragStartCursor.x;
            int dy = cursor.y - g_notch.dragStartCursor.y;
            if (!g_notch.dragging && (dx * dx + dy * dy) > S(6) * S(6)) {
                g_notch.dragging = true;
                // Drag in compact: shrink to the pill so the expanded panel
                // doesn't cover the screen while repositioning. After the
                // drop, hover-peek re-expands if the cursor lingers.
                if (g_notch.expanded) {
                    g_notch.restCompact = true;
                    Collapse();
                }
            }
            if (g_notch.dragging) {
                RECT monitor = MonitorRect();
                int monW = std::max(1, static_cast<int>(monitor.right - monitor.left));
                double frac = static_cast<double>(cursor.x - monitor.left) /
                              static_cast<double>(monW);
                if (frac < 0.0) frac = 0.0;
                if (frac > 1.0) frac = 1.0;
                g_notch.posFrac = frac;
                PositionNotch(g_notch.curW, g_notch.curH);
            }
        }
        return 0;
    }

    case WM_MOUSELEAVE:
        if (g_notch.hoverHit != Hit::None || g_notch.hoverAction != -1) {
            g_notch.hoverHit = Hit::None;
            g_notch.hoverAction = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;

    case WM_LBUTTONDOWN: {
        SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOREDRAW);
        POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        // Clicking outside the inline editor commits it first (the search pill,
        // its clear button, and the add composer's own controls stay live).
        if (g_notch.clipEditSearch || g_notch.clipEditAdd) {
            int paIdx = HitTestActionIndex(point);
            int pk = (paIdx >= 0 && paIdx < static_cast<int>(g_notch.actions.size()))
                         ? g_notch.actions[static_cast<size_t>(paIdx)].kind
                         : -1;
            bool keep = pk == A_ClipSearch || pk == A_ClipSearchClear;
            if (g_notch.clipEditAdd) {
                keep = keep || pk == A_ClipAddSave || pk == A_ClipAddCancel ||
                       pk == A_ClipAddField;
            }
            if (!keep) EndClipEdit(true);
        }
        g_notch.pressActive = true;
        g_notch.dragging = false;
        g_notch.pressHit = HitTest(point);
        g_notch.pressAction = HitTestActionIndex(point);
        if (g_notch.pressAction >= 0 && g_notch.pressAction < static_cast<int>(g_notch.actions.size())) {
            ActionRect& pa = g_notch.actions[static_cast<size_t>(g_notch.pressAction)];
            if (pa.kind == A_ClipScrollTrack) {
                g_notch.clipDrag = true;
                if (g_notch.clipMaxScroll > 0) {
                    double frac = 0.0;
                    if (pa.rect.right - pa.rect.left > pa.rect.bottom - pa.rect.top) {
                        frac = pa.rect.right > pa.rect.left
                                   ? static_cast<double>(point.x - pa.rect.left) /
                                         static_cast<double>(pa.rect.right - pa.rect.left)
                                   : 0.0;
                    } else if (pa.rect.bottom > pa.rect.top) {
                        frac = static_cast<double>(point.y - pa.rect.top) /
                               static_cast<double>(pa.rect.bottom - pa.rect.top);
                    }
                    if (frac < 0.0) frac = 0.0;
                    if (frac > 1.0) frac = 1.0;
                    g_notch.clipScroll = static_cast<int>(frac * g_notch.clipMaxScroll + 0.5);
                }
            }
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        if (g_notch.pressHit == Hit::Progress) {
            g_notch.scrubbing = true;
            g_notch.scrubFrac = ProgressFracFromPoint(point);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        GetCursorPos(&g_notch.dragStartCursor);
        SetCapture(hwnd);
        return 0;
    }

    case WM_LBUTTONUP: {
        if (g_notch.pressActive) {
            ReleaseCapture();
            if (g_notch.scrubbing) {
                g_notch.scrubbing = false;
                std::int64_t dur = g_notch.music.dispDurationTicks
                                       ? g_notch.music.dispDurationTicks
                                       : g_notch.music.durationTicks;
                if (dur > 0) {
                    std::int64_t target = static_cast<std::int64_t>(
                        g_notch.scrubFrac * static_cast<double>(dur));
                    // Optimistic anchor so the knob doesn't snap back while
                    // the session catches up; the next poll eases to truth.
                    g_notch.music.dispPosTicks = target;
                    g_notch.music.dispDurationTicks = dur;
                    g_notch.music.dispTick = GetTickCount64();
                    g_notch.music.dispVelTicksPerMs = g_notch.music.playing ? 10000.0 : 0.0;
                    g_notch.music.lastPolledPosTicks = target;
                    g_notch.music.stuckPolls = 0;
                    g_notch.music.zeroPosPolls = 0;
                    g_notch.music.posStuck = false;
                    SendSeek(target);
                }
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (g_notch.dragging) {
                int permille = static_cast<int>(std::lround(g_notch.posFrac * 1000.0));
                if (g_notch.appWindow) {
                    PostMessageW(g_notch.appWindow, WM_APP_NOTCHMOVED,
                                 static_cast<WPARAM>(permille), 0);
                }
            } else if (g_notch.pressAction >= 0) {
                POINT upPoint{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                if (HitTestActionIndex(upPoint) == g_notch.pressAction) {
                    HandleAction(g_notch.pressAction);
                }
            } else {
                HandleClick(g_notch.pressHit);
            }
            g_notch.pressActive = false;
            g_notch.pressAction = -1;
            g_notch.clipDrag = false;
            g_notch.dragging = false;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }

    case WM_MOUSEWHEEL: {
        int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        int steps = delta / 120;
        if (steps == 0) steps = delta > 0 ? 1 : -1;
        POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        ScreenToClient(hwnd, &point);
        bool overTabs = point.y < S(40);
        int aidx = HitTestActionIndex(point);
        if (aidx >= 0 && aidx < static_cast<int>(g_notch.actions.size()) &&
            g_notch.actions[static_cast<size_t>(aidx)].kind == A_Tab) {
            overTabs = true;
        }
        if (overTabs && g_notch.expanded) {
            int next = g_notch.screen - steps;
            next = (next % kScreenCount + kScreenCount) % kScreenCount;
            SwitchScreen(next);
            return 0;
        }
        int dir = steps > 0 ? -1 : 1;
        if (g_notch.screen == SCR_CLIP) g_notch.clipScroll += dir;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_CLIPBOARDUPDATE: {
        if (!OpenClipboard(hwnd)) return 0;
        ClipItem item;
        item.tick = GetTickCount64();
        bool have = false;
        if (IsClipboardFormatAvailable(CF_HDROP)) {
            HANDLE dropHandle = GetClipboardData(CF_HDROP);
            if (dropHandle) {
                HDROP drop = static_cast<HDROP>(dropHandle);
                UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
                if (count > 0) {
                    wchar_t buf[MAX_PATH]{};
                    DragQueryFileW(drop, 0, buf, MAX_PATH);
                    // Ignore our own re-copy from the strip/preview: it must
                    // not come back as a duplicate front entry.
                    bool ownCopy = g_ownClipPath == buf && GetTickCount64() - g_ownClipTick < 2000;
                    if (!ownCopy) {
                        item.kind = 2;
                        item.text = buf;
                        item.extra = std::to_wstring(count) + L" file(s)";
                        have = true;
                    }
                }
            }
        }
        if (!have && IsClipboardFormatAvailable(CF_BITMAP)) {
            HBITMAP hbitmap = static_cast<HBITMAP>(GetClipboardData(CF_BITMAP));
            if (hbitmap) {
                Gdiplus::Bitmap bmp(hbitmap, nullptr);
                if (bmp.GetLastStatus() == Gdiplus::Ok) {
                    // Ignore our own re-copy (strip/preview click): the same
                    // image must not be saved again as a duplicate clip.
                    bool ownCopy = false;
                    if (!g_ownClipPath.empty() && GetTickCount64() - g_ownClipTick < 2000) {
                        Gdiplus::Bitmap srcBmp(g_ownClipPath.c_str());
                        UINT bw2 = bmp.GetWidth(), bh2 = bmp.GetHeight();
                        if (srcBmp.GetLastStatus() == Gdiplus::Ok &&
                            srcBmp.GetWidth() == bw2 && srcBmp.GetHeight() == bh2 && bw2 && bh2) {
                            auto samePx = [&](int px, int py) {
                                Gdiplus::Color a, b;
                                if (srcBmp.GetPixel(px, py, &a) != Gdiplus::Ok ||
                                    bmp.GetPixel(px, py, &b) != Gdiplus::Ok) return false;
                                return a.GetR() == b.GetR() && a.GetG() == b.GetG() && a.GetB() == b.GetB();
                            };
                            ownCopy = samePx(0, 0) && samePx(static_cast<int>(bw2) - 1, 0) &&
                                      samePx(0, static_cast<int>(bh2) - 1) &&
                                      samePx(static_cast<int>(bw2) / 2, static_cast<int>(bh2) / 2);
                        }
                    }
                    CLSID encoder{};
                    if (!ownCopy && GetEncoderClsid(L"image/png", &encoder) >= 0) {
                        EnsureDir(AppDataDir());
                        wchar_t name[64]{};
                        swprintf_s(name, L"\\clip_%llu.png", static_cast<unsigned long long>(item.tick));
                        std::wstring path = AppDataDir() + name;
                        if (bmp.Save(path.c_str(), &encoder) == Gdiplus::Ok) {
                            item.kind = 1;
                            item.text = path;
                            item.extra = std::to_wstring(bmp.GetWidth()) + L"x" +
                                         std::to_wstring(bmp.GetHeight());
                            have = true;
                        }
                    }
                }
            }
        }
        if (!have && IsClipboardFormatAvailable(CF_UNICODETEXT)) {
            HANDLE data = GetClipboardData(CF_UNICODETEXT);
            if (data) {
                wchar_t* locked = static_cast<wchar_t*>(GlobalLock(data));
                if (locked) {
                    std::wstring text = locked;
                    GlobalUnlock(data);
                    text = Trim(text);
                    bool ownCopy = g_ownClipText == text && GetTickCount64() - g_ownClipTick < 2000;
                    if (!text.empty() && !ownCopy) {
                        if (text.size() > 10000) text.resize(10000);
                        item.kind = 0;
                        item.text = text;
                        item.extra = L"Text";
                        have = true;
                    }
                }
            }
        }
        CloseClipboard();
        if (have) {
            // Re-copying an existing text/file clip moves it to the front
            // instead of adding a duplicate entry.
            int dupAt = -1;
            if (item.kind != 1) {
                for (int i = 0; i < static_cast<int>(g_notch.clips.size()); ++i) {
                    if (g_notch.clips[static_cast<size_t>(i)].kind == item.kind &&
                        g_notch.clips[static_cast<size_t>(i)].text == item.text) { dupAt = i; break; }
                }
            }
            if (dupAt == 0) {
                // Already at the front: nothing changes.
            } else if (dupAt > 0) {
                ClipItem dup = g_notch.clips[static_cast<size_t>(dupAt)];
                dup.extra = item.extra;
                dup.tick = item.tick;
                g_notch.clips.erase(g_notch.clips.begin() + dupAt);
                g_notch.clips.insert(g_notch.clips.begin(), std::move(dup));
                SaveNotchData();
                g_notch.clipToastUntil = GetTickCount64() + 1800;
            } else {
                g_notch.clips.insert(g_notch.clips.begin(), std::move(item));
                while (g_notch.clips.size() > 50) {
                    int rm = -1;
                    for (int i = static_cast<int>(g_notch.clips.size()) - 1; i >= 0; --i) {
                        if (!g_notch.clips[static_cast<size_t>(i)].pinned) { rm = i; break; }
                    }
                    if (rm < 0) break;
                    g_notch.clips.erase(g_notch.clips.begin() + rm);
                }
                SaveNotchData();
                g_notch.clipToastUntil = GetTickCount64() + 1800;
            }
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }



    case kNotchInputDone:
        HandleInputDone(static_cast<int>(wParam), g_inputText);
        return 0;

    case WM_APP_NOTCHLAUNCH: {
        g_notch.userHidden = false;
        g_notch.fsHidden = false;
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        SwitchScreen(SCR_HOME);
        Expand(true);
        PositionNotch(g_notch.curW, g_notch.curH);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_APP_NOTCHHIDE: {
        if (g_notch.userHidden) {
            g_notch.userHidden = false;
            ShowWindow(hwnd, SW_SHOWNOACTIVATE);
            PositionNotch(g_notch.curW, g_notch.curH);
        } else {
            g_notch.userHidden = true;
            ShowWindow(hwnd, SW_HIDE);
        }
        return 0;
    }

    case WM_LBUTTONDBLCLK: {
        g_notch.posFrac = 0.5;
        PositionNotch(g_notch.curW, g_notch.curH);
        if (g_notch.appWindow) {
            PostMessageW(g_notch.appWindow, WM_APP_NOTCHMOVED, 500, 0);
        }
        return 0;
    }

    case WM_APP_NOTCHCENTER: {
        g_notch.posFrac = 0.5;
        PositionNotch(g_notch.curW, g_notch.curH);
        return 0;
    }

    case WM_DESTROY:
        SaveNotchData();
        RemoveClipboardFormatListener(hwnd);
        timeEndPeriod(1);
        if (g_notch.serif) {
            DeleteObject(g_notch.serif);
            g_notch.serif = nullptr;
        }
        if (g_notch.calmBody) { DeleteObject(g_notch.calmBody); g_notch.calmBody = nullptr; }
        if (g_notch.calmBodyBold) { DeleteObject(g_notch.calmBodyBold); g_notch.calmBodyBold = nullptr; }
        if (g_notch.calmMeta) { DeleteObject(g_notch.calmMeta); g_notch.calmMeta = nullptr; }
        if (g_notch.calmMetaBold) { DeleteObject(g_notch.calmMetaBold); g_notch.calmMetaBold = nullptr; }
        if (g_notch.dibDC) {
            if (g_notch.dibOld) SelectObject(g_notch.dibDC, g_notch.dibOld);
            DeleteDC(g_notch.dibDC);
            g_notch.dibDC = nullptr;
        }
        if (g_notch.dib) {
            DeleteObject(g_notch.dib);
            g_notch.dib = nullptr;
        }
        KillTimer(hwnd, kAnimTimer);
        KillTimer(hwnd, kPollTimer);
        if (g_notch.music.art) {
            delete g_notch.music.art;
            g_notch.music.art = nullptr;
        }

        g_notch = Notch{};
#if defined(_MSC_VER)
        g_session = nullptr;
#endif
        return 0;

    default:
        break;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

} // namespace

void RegisterNotchClass(HINSTANCE instance) {
    static bool registered = false;
    if (registered) return;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = NotchProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = kNotchClass;
    RegisterClassExW(&wc);
    registered = true;
}

HWND CreateDesktopNotch(HWND mainWindow, HINSTANCE instance, int initialPermille) {
    RegisterNotchClass(instance);
    g_notch.appWindow = mainWindow;
    int permille = std::max(0, std::min(1000, initialPermille));
    g_notch.posFrac = static_cast<double>(permille) / 1000.0;
    // Startup state: collapsed compact pill resting on the Home (music)
    // screen; hover peeks it open, click pins it.
    g_notch.screen = SCR_HOME;
    g_notch.expanded = false;
    g_notch.restCompact = true;
    g_notch.pinned = false;
    g_notch.pinnedOutsideSince = 0;
    g_notch.peekUntil = 0;
    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED,
                                kNotchClass, L"",
                                WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, instance, nullptr);
    if (hwnd) {
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        LayoutNotch(hwnd);
    }
    return hwnd;
}

void DestroyNotch(HWND notch) {
    if (notch && IsWindow(notch)) DestroyWindow(notch);
}

void LayoutNotch(HWND notch) {
    if (!notch) return;
    g_notch.animating = false;
    g_notch.velW = g_notch.velH = 0;
    g_notch.animLastQpc = 0;
    SizeWH size = TargetSize();
    g_notch.curW = size.w;
    g_notch.curH = size.h;
    g_notch.toW = size.w;
    g_notch.toH = size.h;
    PositionNotch(size.w, size.h);
    SetWindowPos(notch, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOREDRAW);
    InvalidateRect(notch, nullptr, FALSE);
}
