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

// Home panel and backing surface, logical (96-DPI) units.
constexpr int kPanelW = 400;
constexpr int kPanelH = 154;
constexpr int kCollapsedH = 34; // compact pill height: room for 24px artwork + type

enum ActionKind {
    A_None = 0,
    A_Play,
    A_Prev,
    A_Next,
    A_Progress,
    A_TimerChip,
    A_TimerPause,
    A_TimerCancel,
    A_TimerDismiss,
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
    // Clean UI family (Segoe UI) used across the island.
    HFONT calmBody = nullptr;
    HFONT calmBodyBold = nullptr;
    HFONT calmMeta = nullptr;
    HFONT calmMetaBold = nullptr;
    HFONT calmTime = nullptr; // tabular numerals for elapsed/duration labels
    int clipFilter = 0; // 0 all, 1 pinned, 2 text, 3 images, 4 files
    std::wstring clipSearch;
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

    double posFrac = 0.5;
    bool pressActive = false;
    bool dragging = false;
    POINT dragStartCursor{};
    Hit pressHit = Hit::None;
    // Deferred single-click for body toggles and transport buttons: a
    // click is held until the double-click interval expires, so a
    // double-click (the center gesture) can cancel it instead of firing
    // pause/next/toggle from its constituent presses. See WM_LBUTTONUP,
    // WM_LBUTTONDBLCLK and PumpPendingClick.
    bool pendingClick = false;
    ULONGLONG pendingClickAt = 0;
    int pendingKind = -1; // transport action kind, -1 = body click
    bool pendingExpand = false; // body click: expanded state desired
    POINT pendingPoint{}; // screen cursor at the deferred click
    // Third click of a triple-click sequence (arriving right after a
    // DBLCLK at the same spot) is swallowed rather than firing whatever
    // action the recentered pill put under the cursor.
    bool pressSwallowed = false;
    ULONGLONG swallowUntil = 0;
    POINT swallowPoint{};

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
    int regionRadL = -1, regionRadR = -1; // last SetWindowRgn side radii
    bool animating = false;

    Hit hoverHit = Hit::None;
    bool refreshing = false;
    ULONGLONG refreshStartedTick = 0;

    double eqCur[5] = {0.5, 0.5, 0.5, 0.5, 0.5};
    ULONGLONG eqLastTick = 0;

    RECT progressRect{};
    bool scrubbing = false;
    double scrubFrac = 0.0;

    // Trackpad edge slides (see OnAnimTick): vertical travel accumulated
    // while the cursor is pinned to a monitor side edge. Right edge drives
    // volume keys, left edge skips tracks. Opt out with edgeslide=0 in
    // notch_data.txt.
    bool edgeSlide = true;
    int edgeSide = 0; // -1 left strip, 0 none, 1 right strip
    int edgeAccum = 0; // accumulated vertical travel (px) in current strip
    ULONGLONG edgeLastTick = 0;
    double edgeVel = 0; // EMA cursor velocity in strip (px/s, signed)
    ULONGLONG edgeCoolUntil = 0; // track-skip re-arm deadline
};

Notch g_notch;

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
void Expand(bool pin);
void PumpPendingClick(bool force);
void StartTimerMinutes(int minutes);
void StartCustomTimerMs(ULONGLONG ms);

// ---------------------------------------------------------------------------
// Persistence (notch_data.txt beside config.ini)
std::wstring NotchDataPath() {
    return AppDataDir() + L"\\notch_data.txt";
}

void SaveNotchData() {
    std::wstring out = L"edgeslide=" + std::wstring(g_notch.edgeSlide ? L"1" : L"0") + L"\n";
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
        if (line.rfind(L"edgeslide=", 0) == 0) {
            g_notch.edgeSlide = line.size() > 10 && line[10] == L'1';
        } else if (line.rfind(L"alarm=", 0) == 0) {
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
    int y = notchRect.bottom - static_cast<int>(std::lround(g_notch.curH)) - S(6) - h;
    if (y < monitor.top) y = monitor.top;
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
int BottomRadiusFor(int w, int h);
HRGN ShapeRegion(int w, int h, int rBottom, int rTopL, int rTopR, int dilate);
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
                  // 5 focus, 6 stopwatch, 7 music paused, 9 idle
    std::wstring text;
    std::wstring timerText;
    bool art = false;
    bool eq = false;
    bool dot = false;
    COLORREF dotColor = RGB(0x5B, 0x8D, 0xEF);
};

CompactInfo GetCompactInfo() {
    CompactInfo info;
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
    if (musicShown) {
        info.kind = g_notch.music.playing ? 3 : 7;
        info.art = true;
        info.eq = true;
        info.text = g_notch.music.title;
        int runningTimer = SoonestTimerIndex();
        if (runningTimer >= 0 &&
            g_notch.timers[static_cast<size_t>(runningTimer)].state == 1) {
            info.timerText = FormatRemaining(
                CountdownRemainingMs(g_notch.timers[static_cast<size_t>(runningTimer)]));
        } else if (g_notch.focusRunning) {
            info.timerText = FormatRemaining(FocusRemainingMs());
        } else if (g_notch.swRunning) {
            info.timerText = FormatRemaining(StopwatchElapsedMs());
        }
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
    info.kind = 9;
    info.dot = true;
    info.dotColor = theme::kAccent;
    info.text = ClockText();
    return info;
}

SizeWH CollapsedSize() {
    // Fixed outer width keeps the island steady as titles, timers and toasts change.
    return {static_cast<double>(S(204)), static_cast<double>(S(kCollapsedH))};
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
    int expandedR = S(36);
    return static_cast<int>(std::lround(collapsedR + (expandedR - collapsedR) * f));
}

int BottomRadiusFor(int, int) {
    // Straight sides: no flare past the pill sides at the bottom edge.
    return 0;
}

// Per-side top radii for a pill of size (w, h) at the current notch
// position. Away from the screen edges both sides keep the full morph
// radius; as a side approaches its monitor edge the radius shrinks
// linearly with the remaining distance (side radius = distance to the
// edge, in px) until it reaches 0 — a square corner — exactly when the
// pill side touches the screen edge. Because posFrac/pillX update every
// frame while dragging or morphing, the corner squares off gradually.
// The pill position math mirrors PresentFrame's clamp exactly.
void SideRadiiFor(int w, int h, int& rLeft, int& rRight) {
    int base = RadiusFor(static_cast<double>(w), h);
    RECT monitor = MonitorRect();
    int monLeft = static_cast<int>(monitor.left);
    int monRight = static_cast<int>(monitor.right);
    int monW = monRight - monLeft;
    double pos = std::max(0.0, std::min(g_notch.posFrac, 1.0));
    int centerX = monLeft + static_cast<int>(std::lround(pos * monW));
    int maxPillX = std::max(monLeft, monRight - w);
    int pillX = std::max(monLeft, std::min(centerX - w / 2, maxPillX));
    int distL = std::max(0, pillX - monLeft);
    int distR = std::max(0, (monRight - w) - pillX);
    rLeft = std::min(base, distL);
    rRight = std::min(base, distR);
}

// Flush-bottom pill shape with flared bottom corners: the black extends past
// the pill sides along the screen edge, then sweeps inward (concave) to
// the vertical sides; deep radius at the top. Origin (ox, oy) lets the
// same path build a slightly dilated region for clipping/hit-testing.
// rBottom is the flare amount beyond each side. Top radii are per side
// (0 = square corner on that side, e.g. when the pill side rests flush
// against the screen edge; see SideRadiiFor).
void AddNotchPath(Gdiplus::GraphicsPath& path, int ox, int oy, int w, int h, int rBottom,
                  int rTopL, int rTopR) {
    auto clampR = [&](int r) {
        int c = std::max(0, std::min(r, std::min(w, h)));
        if (c > w / 2) c = w / 2;
        return c;
    };
    int rtL = clampR(rTopL);
    int rtR = clampR(rTopR);
    int flare = std::max(0, rBottom);
    int fy = std::min(S(26), std::max(0, h - std::max(rtL, rtR)));
    if (fy <= 0) flare = 0;
    path.StartFigure();
    path.AddLine(ox + rtL, oy, ox + w - rtR, oy);
    if (rtR > 0) {
        path.AddArc(ox + w - 2 * rtR, oy, 2 * rtR, 2 * rtR, 270, 90);
    }
    path.AddLine(ox + w, oy + rtR, ox + w, oy + h - fy);
    if (flare > 0) {
        path.AddBezier(Gdiplus::PointF(static_cast<Gdiplus::REAL>(ox + w),
                                       static_cast<Gdiplus::REAL>(oy + h - fy)),
                       Gdiplus::PointF(static_cast<Gdiplus::REAL>(ox + w),
                                       static_cast<Gdiplus::REAL>(oy + h - fy * 0.45f)),
                       Gdiplus::PointF(static_cast<Gdiplus::REAL>(ox + w + flare * 0.25f),
                                       static_cast<Gdiplus::REAL>(oy + h)),
                       Gdiplus::PointF(static_cast<Gdiplus::REAL>(ox + w + flare),
                                       static_cast<Gdiplus::REAL>(oy + h)));
        path.AddLine(ox + w + flare, oy + h, ox - flare, oy + h);
        path.AddBezier(Gdiplus::PointF(static_cast<Gdiplus::REAL>(ox - flare),
                                       static_cast<Gdiplus::REAL>(oy + h)),
                       Gdiplus::PointF(static_cast<Gdiplus::REAL>(ox - flare * 0.25f),
                                       static_cast<Gdiplus::REAL>(oy + h)),
                       Gdiplus::PointF(static_cast<Gdiplus::REAL>(ox),
                                       static_cast<Gdiplus::REAL>(oy + h - fy * 0.45f)),
                       Gdiplus::PointF(static_cast<Gdiplus::REAL>(ox),
                                       static_cast<Gdiplus::REAL>(oy + h - fy)));
    } else {
        path.AddLine(ox + w, oy + h, ox, oy + h);
    }
    path.AddLine(ox, oy + h - fy, ox, oy + rtL);
    if (rtL > 0) {
        path.AddArc(ox, oy, 2 * rtL, 2 * rtL, 180, 90);
    }
    path.CloseFigure();
}

HRGN ShapeRegion(int w, int h, int rBottom, int rTopL, int rTopR, int dilate) {
    Gdiplus::GraphicsPath path;
    AddNotchPath(path, -dilate, -dilate, w + dilate * 2, h + dilate * 2, rBottom + dilate,
                 rTopL + dilate, rTopR + dilate);
    Gdiplus::Region region(&path);
    HDC dc = CreateCompatibleDC(nullptr);
    if (!dc) return nullptr;
    Gdiplus::Graphics g(dc);
    HRGN hrgn = region.GetHRGN(&g);
    DeleteDC(dc);
    return hrgn;
}

double ExpandedWidth() {
    return static_cast<double>(S(400));
}

SizeWH ExpandedSize() {
    return {ExpandedWidth(), static_cast<double>(S(154))};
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
    if (kind == 4) {
        const int barW = S(12), barH = S(2), gap = S(3);
        const int totalH = barH * 3 + gap * 2;
        int y = cy - totalH / 2;
        for (int i = 0; i < 3; ++i) {
            theme::FillRound(dc, RECT{cx - barW / 2, y, cx + barW / 2, y + barH},
                             std::max(1, barH / 2), color);
            y += barH + gap;
        }
        return;
    }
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

void DrawEqBars(HDC dc, int x, int cy, bool playing) {
    constexpr int kBars = 5;
    // Calm frozen waveform while paused; gentle arched envelope while playing.
    constexpr double kFrozen[kBars] = {0.28, 0.62, 0.42, 0.78, 0.46};
    constexpr double kEnvelope[kBars] = {0.68, 0.92, 1.00, 0.88, 0.64};
    float eqW = static_cast<float>(EqWidth());
    float barW = std::max(1.5f, eqW * 0.115f);
    float stepX = (eqW - barW) / static_cast<float>(kBars - 1);
    float maxH = static_cast<float>(S(13));
    float minH = static_cast<float>(S(3));
    double t = static_cast<double>(GetTickCount64()) / 1000.0;

    COLORREF gradientStart = g_notch.music.hasTint
                                 ? LerpColor(g_notch.music.tintBright, RGB(0xF2, 0xF2, 0xF4), 0.30)
                                 : RGB(0xD8, 0xE2, 0xF5);
    COLORREF gradientEnd = g_notch.music.hasTint
                               ? LerpColor(g_notch.music.tintMid, RGB(0xF2, 0xF2, 0xF4), 0.18)
                               : theme::kAccent;

    // Ease displayed heights toward their targets with a dt-corrected
    // exponential step: dropped/coalesced timer frames then glide instead
    // of jumping between sampled sine values.
    ULONGLONG nowTick = GetTickCount64();
    double dt = g_notch.eqLastTick ? static_cast<double>(nowTick - g_notch.eqLastTick) / 1000.0
                                   : 0.016;
    g_notch.eqLastTick = nowTick;
    if (dt > 0.1) dt = 0.1;
    double step = 1.0 - std::exp(-dt * 14.0);

    // Floating-point capsule layout keeps all bars strictly inside EqWidth()
    // at every DPI (integer S(2) rounded up at 125% DPI and overflowed).
    Gdiplus::Graphics g(dc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    for (int i = 0; i < kBars; ++i) {
        double v;
        if (playing) {
            double bounce = std::sin(t * (4.4 + i * 0.9) + i * 1.7);
            double shimmer = std::sin(t * 7.2 + i * 2.3);
            v = (0.52 + 0.30 * bounce + 0.14 * shimmer) * kEnvelope[i];
            if (v < 0.20) v = 0.20;
            if (v > 1.0) v = 1.0;
            v = std::pow(v, 1.2);
        } else {
            v = kFrozen[i];
        }
        g_notch.eqCur[i] += (v - g_notch.eqCur[i]) * step;
        v = g_notch.eqCur[i];
        float hgt = minH + static_cast<float>(v) * (maxH - minH);
        float bx = static_cast<float>(x) + static_cast<float>(i) * stepX;
        float by = static_cast<float>(cy) - hgt * 0.5f;
        float d = std::min(barW, hgt);

        COLORREF color = playing
                             ? LerpColor(gradientStart, gradientEnd,
                                         static_cast<double>(i) / static_cast<double>(kBars - 1))
                             : RGB(0x6E, 0x6E, 0x76);
        Gdiplus::GraphicsPath pill;
        pill.AddArc(bx, by, d, d, 180.0f, 180.0f);
        pill.AddArc(bx, by + hgt - d, d, d, 0.0f, 180.0f);
        pill.CloseFigure();
        Gdiplus::SolidBrush brush(ToGdiColor(color));
        g.FillPath(&brush, &pill);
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
    const int edgePad = S(16);
    int x = edgePad;
    CompactInfo info = GetCompactInfo();
    if (info.art) {
        int art = S(24);
        // Concentric with the pill's top-left arc (center at
        // (radius, radius) for the flush-bottom path): the circular
        // artwork then follows the pill's roundness with a uniform gap
        // all around, instead of the old fixed 16px side pad, which left
        // a wide gap at the left but only ~2px at the top of the arc.
        // The radius mirrors AddNotchPath's clamp on the fill path, and
        // uses the left side radius: as the pill reaches the left screen
        // edge that corner squares off (radius -> 0), but the artwork
        // must stay inside the pill, so its center is clamped to at
        // least art/2 + inset from the left/top edges (equal to the
        // radius at rest, so the artwork does not move until the corner
        // actually starts squaring).
        int radL = 0, radR = 0;
        SideRadiiFor(width, height, radL, radR);
        radL = std::max(0, std::min(radL, std::min(width, height)));
        if (radL > width / 2) radL = width / 2;
        int inset = std::max(0, (height - art) / 2);
        int artCx = std::max(radL, art / 2 + inset);
        int artCy = std::max(radL, art / 2 + inset);
        RECT thumb{artCx - art / 2, artCy - art / 2, artCx - art / 2 + art,
                   artCy - art / 2 + art};
        DrawArt(dc, thumb);
        x = thumb.right + S(10);
        int rightX = width - S(12) - EqWidth();
        int textRight = rightX - S(10);
        if (!info.timerText.empty()) {
            int chipW = S(48);
            RECT timerChip{rightX - S(8) - chipW, cy - S(9), rightX - S(8), cy + S(9)};
            theme::FillRound(dc, timerChip, S(8), g_notch.cRaised);
            theme::StrokeRound(dc, timerChip, S(8), g_notch.cHairline, 1.0f);
            DrawNotchLabel(dc, info.timerText, timerChip, g_notch.calmMetaBold,
                           g_notch.cText, 1);
            textRight = timerChip.left - S(8);
        }
        DrawEqBars(dc, rightX, cy, g_notch.music.playing);
        DrawNotchLabel(dc, info.text, RECT{x, 0, textRight, height},
                       g_notch.calmMeta, theme::kText, 1);
        return;
    }
    if (info.dot) {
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
    int textRight = width - edgePad;
    if (!info.timerText.empty()) {
        const int chipW = S(48);
        RECT timerChip{width - edgePad - chipW, cy - S(9), width - edgePad, cy + S(9)};
        theme::FillRound(dc, timerChip, S(8), g_notch.cRaised);
        theme::StrokeRound(dc, timerChip, S(8), g_notch.cHairline, 1.0f);
        DrawNotchLabel(dc, info.timerText, timerChip, g_notch.calmMetaBold, g_notch.cText, 1);
        textRight = timerChip.left - S(8);
    }
    DrawNotchLabel(dc, info.text, RECT{x, 0, textRight, height}, font, color,
                   info.kind == 7 ? 1 : 0);
}


// ---------------------------------------------------------------------------
// Action registration: painters register clickable rects; HitTest walks this
// list in reverse so small buttons drawn over rows win.
// Offset applied to registered rects while the Home panel is laid out at its
// fixed final size and slid inside the animating pill (see RenderNotch).
int g_paintOffX = 0;
int g_paintOffY = 0;

int RegAction(const RECT& rect, int kind, int param = 0) {
    if (rect.right <= rect.left || rect.bottom <= rect.top) return -1;
    ActionRect a;
    a.rect = rect;
    OffsetRect(&a.rect, g_paintOffX, g_paintOffY);
    a.kind = kind;
    a.param = param;
    g_notch.actions.push_back(a);
    return static_cast<int>(g_notch.actions.size()) - 1;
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
        Gdiplus::Graphics g(dc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        Gdiplus::GraphicsPath ring;
        AddRoundPath(ring, rect, artRad);
        Gdiplus::Pen pen(Gdiplus::Color(30, 255, 255, 255), 1.0f);
        g.DrawPath(&pen, &ring);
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




void PaintHome(HDC dc, int width, int height) {
    int pad = S(18);
    // Song home: the music panel.
    bool shown = g_notch.music.hasSession && !g_notch.music.title.empty();
    COLORREF tintMid = g_notch.music.hasTint ? g_notch.music.tintMid : theme::kAccent;
    const int artSize = S(60);
    const int artY = S(14);
    RECT art{pad, artY, pad + artSize, artY + artSize};
    DrawArt(dc, art);
    int textX = art.right + S(16);
    int titleRight = width - pad;
    if (shown && g_notch.music.playing) {
        titleRight = width - pad - EqWidth() - S(12);
        DrawEqBars(dc, width - pad - EqWidth(), artY + artSize / 2, true);
    }
    DrawNotchLabel(dc, shown ? g_notch.music.title : L"No music playing",
                   RECT{textX, artY + S(4), titleRight, artY + S(28)}, SerifFont(),
                   shown ? g_notch.cText : g_notch.cSecondary, 0);
    std::wstring artist = shown ? g_notch.music.artist : L"Play a song in Spotify or your browser";
    if (shown && !g_notch.music.app.empty() && !artist.empty()) artist += L" \xB7 " + g_notch.music.app;
    DrawNotchLabel(dc, artist, RECT{textX, artY + S(30), width - pad, artY + S(50)},
                   g_notch.calmMeta, g_notch.cSecondary, 0);

    std::int64_t pos = MusicPositionTicks();
    std::int64_t dur = g_notch.music.durationTicks;
    double frac = dur > 0 ? static_cast<double>(pos) / static_cast<double>(dur) : 0.0;
    if (frac < 0) frac = 0;
    if (frac > 1) frac = 1;
    double drawFrac = g_notch.scrubbing ? g_notch.scrubFrac : frac;
    std::int64_t drawPos = g_notch.scrubbing
                               ? static_cast<std::int64_t>(g_notch.scrubFrac * static_cast<double>(dur))
                               : pos;
    int progY = artY + artSize + S(12);
    RECT elapsedR{pad, progY - S(3), pad + S(64), progY + S(13)};
    RECT durR{width - pad - S(64), progY - S(3), width - pad, progY + S(13)};
    RECT progress{pad + S(68), progY + S(3), width - pad - S(68), progY + S(7)};
    g_notch.progressRect = progress;
    OffsetRect(&g_notch.progressRect, g_paintOffX, g_paintOffY);
    theme::FillRound(dc, progress, S(2), RGB(0x2C, 0x2C, 0x2C));
    RegAction(progress, A_Progress, 0);
    if (drawFrac > 0.0) {
        RECT filled = progress;
        filled.right = progress.left + static_cast<int>((progress.right - progress.left) * drawFrac);
        if (filled.right > filled.left) {
            COLORREF fill = g_notch.music.hasTint
                                ? LerpColor(tintMid, RGB(0xE8, 0xEA, 0xEC), 0.55)
                                : tintMid;
            theme::FillRound(dc, filled, S(2), fill);
        }
    }
    DrawNotchLabel(dc, FormatClock(drawPos), elapsedR, g_notch.calmTime, g_notch.cSecondary, 0);
    DrawNotchLabel(dc, FormatClock(dur), durR, g_notch.calmTime, g_notch.cSecondary, 2);

    // Grouped transport cluster: three softly shaded circular controls with
    // a slightly stronger primary play/pause button.
    const int playSize = S(44), sideSize = S(36);
    const int controlGap = S(20);
    const int totalW = sideSize + controlGap + playSize + controlGap + sideSize;
    const int gx = (width - totalW) / 2;
    const int controlCY = height - S(12) - playSize / 2;
    RECT prevR{gx, controlCY - sideSize / 2, gx + sideSize,
               controlCY - sideSize / 2 + sideSize};
    RECT playR{prevR.right + controlGap, controlCY - playSize / 2,
               prevR.right + controlGap + playSize, controlCY - playSize / 2 + playSize};
    RECT nextR{playR.right + controlGap, controlCY - sideSize / 2,
               playR.right + controlGap + sideSize, controlCY - sideSize / 2 + sideSize};
    auto drawControl = [&](const RECT& rect, int action, int glyph, bool primary) {
        int idx = RegAction(rect, action, 0);
        RECT r = PressShrink(rect, idx);
        bool hot = idx == g_notch.hoverAction;
        COLORREF top = primary ? (hot ? RGB(0x46, 0x47, 0x4C) : RGB(0x38, 0x39, 0x3E))
                               : (hot ? RGB(0x31, 0x32, 0x35) : RGB(0x26, 0x27, 0x2A));
        COLORREF bottom = primary ? (hot ? RGB(0x2B, 0x2C, 0x30) : RGB(0x21, 0x22, 0x25))
                                  : (hot ? RGB(0x20, 0x21, 0x23) : RGB(0x16, 0x17, 0x19));
        COLORREF edge = g_notch.cHairline;
        if (shown && g_notch.music.hasTint) {
            double topMix = primary ? 0.10 : 0.06;
            double bottomMix = primary ? 0.07 : 0.04;
            if (hot) {
                topMix += 0.03;
                bottomMix += 0.02;
            }
            top = LerpColor(top, g_notch.music.tintBright, topMix);
            bottom = LerpColor(bottom, g_notch.music.tintMid, bottomMix);
            edge = LerpColor(edge, g_notch.music.tintMid, 0.15);
        }
        Gdiplus::Graphics g(dc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        Gdiplus::GraphicsPath path;
        path.AddEllipse(Gdiplus::Rect(r.left, r.top, r.right - r.left, r.bottom - r.top));
        Gdiplus::LinearGradientBrush brush(Gdiplus::Point(r.left, r.top),
                                           Gdiplus::Point(r.left, r.bottom),
                                           ToGdiColor(top), ToGdiColor(bottom));
        g.FillPath(&brush, &path);
        Gdiplus::Pen pen(ToGdiColor(edge), 1.0f);
        g.DrawPath(&pen, &path);
        COLORREF fg = shown ? g_notch.cText : g_notch.cMuted;
        DrawTransportGlyph(dc, r, glyph, fg);
    };
    drawControl(prevR, A_Prev, 0, false);
    drawControl(playR, A_Play, g_notch.music.playing ? 2 : 1, true);
    drawControl(nextR, A_Next, 3, false);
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
    if (!g_notch.expanded) Expand(false);
    MessageBeep(MB_OK);
    if (g_notch.hwnd) InvalidateRect(g_notch.hwnd, nullptr, FALSE);
}


void RenderNotch(HDC dc, int width, int height, int dstX = 0, int dstY = 0) {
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

    int radiusL = 0, radiusR = 0;
    SideRadiiFor(rc.right, rc.bottom, radiusL, radiusR);
    int bottomRadius = BottomRadiusFor(rc.right, rc.bottom);
    {
        Gdiplus::Graphics g(memory);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        Gdiplus::GraphicsPath path;
        // Extend 2px below the surface: a path edge exactly at y=height leaves
        // the bottom row mostly transparent, showing a 1px gap at the screen edge.
        AddNotchPath(path, 0, 0, rc.right, rc.bottom + 2, bottomRadius, radiusL, radiusR);
        // No drawn drop shadow: this render surface is cropped to the pill,
        // so offset shadow steps only survived as banded crescents along
        // the top corners (the visible "shadow line" artifact). The
        // antialiased path edge alone gives a clean, smooth corner.
        COLORREF topC = g_notch.cPillTop;
        COLORREF botC = g_notch.cPillBottom;
        if (g_notch.music.hasTint) {
            // Subtle whisper of the album palette over pure black obsidian.
            const double topTint = 0.20 + 0.12 * f;
            const double bottomTint = 0.08 + 0.10 * f;
            topC = LerpColor(g_notch.cPillTop, g_notch.music.tintTop, topTint);
            botC = LerpColor(g_notch.cPillBottom, g_notch.music.tintBottom, bottomTint);
        }
        Gdiplus::LinearGradientBrush gradient(
            Gdiplus::PointF(0.0f, 0.0f),
            Gdiplus::PointF(0.0f, static_cast<Gdiplus::REAL>(rc.bottom)), ToGdiColor(topC),
            ToGdiColor(botC));
        g.FillPath(&gradient, &path);
        // Outline as a 1px fill band inside the pill boundary, not a pen
        // stroke on the boundary: a centered pen puts half its width
        // outside the silhouette, where its antialiased pixels sit over
        // transparency and composite with whatever is behind the notch
        // (reading light over light backgrounds, and bulging past the
        // fill radius at the top corners). Here the whole path is
        // painted in the constant outline color, then the interior is
        // refilled with the gradient using the path inset by 1px on the
        // left/right/top (radii reduced by 1, arc centers unchanged),
        // so the band's outer radius equals the pill radius exactly, the
        // band lies entirely over opaque fill, and the color never varies
        // with the album tint or the background. The bottom stays flush and
        // unstroked (both paths end 2px below the surface).
        {
            Gdiplus::SolidBrush outlineBrush(ToGdiColor(theme::kHairline));
            g.FillPath(&outlineBrush, &path);
            Gdiplus::GraphicsPath inner;
            int innerBottom = std::max(0, bottomRadius - 1);
            AddNotchPath(inner, 1, 1, rc.right - 2, rc.bottom + 1, innerBottom,
                         std::max(0, radiusL - 1), std::max(0, radiusR - 1));
            g.FillPath(&gradient, &inner);
        }
    }

    int saved = SaveDC(memory);
    // Keep the raster clip well outside the antialiased edge so its pixel
    // steps cannot cut into the smooth corner fringe.
    HRGN clip = ShapeRegion(rc.right, rc.bottom, bottomRadius, radiusL, radiusR, 6);
    if (clip) SelectClipRgn(memory, clip);

    // The Home panel is laid out once at its final size and anchored to the
    // bottom-center of the pill, so while the pill springs open/closed (and
    // overshoots) the controls stay still on screen and are merely revealed
    // by the clip, instead of re-laying out every frame (the jitter).
    auto paintHomeFixed = [&]() {
        SizeWH full = ExpandedSize();
        int pw = static_cast<int>(std::lround(full.w));
        int ph = static_cast<int>(std::lround(full.h));
        g_paintOffX = (rc.right - pw) / 2;
        g_paintOffY = rc.bottom - ph;
        SetViewportOrgEx(memory, g_paintOffX, g_paintOffY, nullptr);
        PaintHome(memory, pw, ph);
        SetViewportOrgEx(memory, 0, 0, nullptr);
        g_paintOffX = 0;
        g_paintOffY = 0;
    };

    g_notch.actions.clear();
    if (!g_notch.expanded && f < 0.55) {
        DrawCollapsed(memory, rc.right, rc.bottom);
    } else if (g_notch.expanded && f >= 0.55) {
        paintHomeFixed();
    } else if (g_notch.expanded) {
        DrawCollapsed(memory, rc.right, rc.bottom);
    } else {
        paintHomeFixed();
    }

    RestoreDC(memory, saved);
    DeleteObject(clip);

    BitBlt(dc, dstX, dstY, rc.right, rc.bottom, memory, 0, 0, SRCCOPY);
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
    int offsetY = winH - h;
    if (offsetY < 0) offsetY = 0;

    std::memset(g_notch.dibBits, 0, static_cast<size_t>(winW) * static_cast<size_t>(winH) * 4);
    RenderNotch(g_notch.dibDC, w, h, offsetX, offsetY);

    // The outline is painted inside RenderNotch as a 1px fill band (see
    // there): stroking the boundary path here put half the pen outside
    // the silhouette, mismatching the fill radii and letting the
    // background/tint show through the stroke's antialiased edge pixels.
    RECT monitor = MonitorRect();
    int monLeft = static_cast<int>(monitor.left);
    int monRight = static_cast<int>(monitor.right);
    int monW = monRight - monLeft;
    // Clamp the visible pill to the monitor, not the wider transparent
    // backing DIB. This preserves existing saved positions while allowing
    // the pill itself to sit flush at either edge.
    double pos = std::max(0.0, std::min(g_notch.posFrac, 1.0));
    int centerX = monLeft + static_cast<int>(std::lround(pos * monW));
    int maxPillX = std::max(monLeft, monRight - w);
    int pillX = std::max(monLeft, std::min(centerX - w / 2, maxPillX));
    int x = pillX - offsetX;

    // Hit area follows the pill shape inside the constant-size window;
    // the visible shape comes from the layered alpha. Only rebuild the
    // region when the pill size or side radii actually changed (radii
    // change as the pill nears a screen edge, even at a fixed size), and
    // never request a redraw for it (FALSE): requesting one made WM_PAINT
    // present the same frame a second time on top of the layered present
    // above, doubling per-frame render cost during morphs.
    int sideL = 0, sideR = 0;
    SideRadiiFor(w, h, sideL, sideR);
    if (w != g_notch.regionW || h != g_notch.regionH || sideL != g_notch.regionRadL ||
        sideR != g_notch.regionRadR) {
        HRGN region = ShapeRegion(w, h, BottomRadiusFor(w, h), sideL, sideR, 8);
        if (region) {
            OffsetRgn(region, offsetX, offsetY);
            SetWindowRgn(hwnd, region, FALSE);
            g_notch.regionW = w;
            g_notch.regionH = h;
            g_notch.regionRadL = sideL;
            g_notch.regionRadR = sideR;
        }
    }

    g_notch.presentW = w;
    g_notch.presentH = h;
    POINT dst{x, monitor.bottom - winH};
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
        point.x -= std::max(0, (g_notch.dibW - static_cast<int>(std::lround(g_notch.curW))) / 2);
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
        point.x -= std::max(0, (g_notch.dibW - static_cast<int>(std::lround(g_notch.curW))) / 2);
    }
    if (g_notch.dibH > 0) {
        point.y -= std::max(0, g_notch.dibH - static_cast<int>(std::lround(g_notch.curH)));
    }
    if (!g_notch.expanded) return -1;
    for (int i = static_cast<int>(g_notch.actions.size()) - 1; i >= 0; --i) {
        RECT r = g_notch.actions[static_cast<size_t>(i)].rect;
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

// Real volume keys (not WASAPI): Windows raises its volume flyout and
// handles the endpoint step itself. Send by virtual key only — with a
// scan code set, Windows translates the (easy-to-get-wrong) E0 scan code
// instead, and volume-up silently does nothing.
void SendVolumeKey(bool up) {
    INPUT input{};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = up ? VK_VOLUME_UP : VK_VOLUME_DOWN;
    SendInput(1, &input, sizeof(input));
    input.ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(1, &input, sizeof(input));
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

    // Fire a deferred body/transport click once its double-click window
    // has expired without a DBLCLK arriving (see WM_LBUTTONUP).
    PumpPendingClick(false);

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
        int tickDy = (g_notch.lastCursor.x || g_notch.lastCursor.y)
                         ? cursor.y - g_notch.lastCursor.y
                         : 0;
        if (tickDy > 300 || tickDy < -300) tickDy = 0; // teleport, not a slide
        RECT windowRect{};
        GetWindowRect(g_notch.hwnd, &windowRect);
        int pillW = static_cast<int>(std::lround(g_notch.curW));
        int pillH = static_cast<int>(std::lround(g_notch.curH));
        int pillLeft = windowRect.left + static_cast<int>(std::max(0L, ((windowRect.right - windowRect.left) - pillW) / 2));
        int pillTop = windowRect.bottom - pillH;
        RECT nearRect{pillLeft, pillTop, pillLeft + pillW, windowRect.bottom};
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

        // Trackpad edge slides: while the cursor stays pinned to a
        // monitor side edge, accumulated vertical travel drives actions
        // — right edge: volume keys (down = quieter, up = louder); left
        // edge: track skips (down = next, up = previous). The bottom strip
        // is excluded (the notch lives there), travel must accumulate
        // past a step while in the strip at sufficient speed (see the
        // speed/distance logic below), and leaving the strip or pausing
        // resets it, so parking/passing along an edge is inert.
        {
            int side = 0;
            int strip = std::max(2, S(2));
            if (cursor.y <= monitor.bottom - S(60)) {
                if (cursor.x >= monitor.right - strip) side = 1;
                else if (cursor.x <= monitor.left + strip - 1) side = -1;
            }
            bool active = g_notch.edgeSlide && !g_notch.userHidden &&
                          !g_notch.pressActive && side != 0;
            if (!active || side != g_notch.edgeSide) {
                g_notch.edgeSide = side;
                g_notch.edgeAccum = 0;
                g_notch.edgeVel = 0;
                g_notch.edgeCoolUntil = 0;
                g_notch.edgeLastTick = now;
            } else {
                // Speed/distance logic:
                // - Velocity (EMA of per-tick dy/dt) distinguishes a
                //   deliberate slide from creeping along the edge toward
                //   a corner: below the speed floor nothing fires and
                //   banked distance decays away instead of firing late.
                // - Volume steps scale inversely with speed (fast flick =
                //   bigger jump, slow slide = fine steps); track skips do
                //   the opposite (fast flick = one skip, wider spacing).
                // - A fired skip re-arms after a cooldown, so one long
                //   slide cannot burn through several tracks.
                double dtSec = static_cast<double>(now - g_notch.edgeLastTick) / 1000.0;
                if (now - g_notch.edgeLastTick > 800) {
                    g_notch.edgeAccum = 0;
                    g_notch.edgeVel = 0;
                }
                g_notch.edgeLastTick = now;
                if (dtSec < 0.001) dtSec = 0.001;
                if (dtSec > 0.1) dtSec = 0.1;
                double instVel = static_cast<double>(tickDy) / dtSec;
                g_notch.edgeVel = g_notch.edgeVel * 0.65 + instVel * 0.35;
                double speed = std::abs(g_notch.edgeVel);
                if (tickDy > 1 || tickDy < -1) g_notch.edgeAccum += tickDy; // jitter deadzone
                if (side > 0) {
                    if (speed < 90.0) {
                        g_notch.edgeAccum = g_notch.edgeAccum * 3 / 4; // creep: forget distance
                    } else {
                        double scale = std::clamp(500.0 / speed, 0.5, 1.75);
                        int step = std::max(6, static_cast<int>(std::lround(S(36) * scale)));
                        while (g_notch.edgeAccum >= step) {
                            SendVolumeKey(false);
                            g_notch.edgeAccum -= step;
                        }
                        while (g_notch.edgeAccum <= -step) {
                            SendVolumeKey(true);
                            g_notch.edgeAccum += step;
                        }
                    }
                } else {
                    if (speed < 150.0) {
                        g_notch.edgeAccum = g_notch.edgeAccum * 3 / 4;
                    } else if (now < g_notch.edgeCoolUntil) {
                        g_notch.edgeAccum = 0; // re-arming after a skip: discard travel
                    } else {
                        double scale = std::clamp(speed / 500.0, 1.0, 2.0);
                        int step = std::max(16, static_cast<int>(std::lround(S(72) * scale)));
                        while (g_notch.edgeAccum >= step) {
                            SendMediaCommand(2); // next track
                            g_notch.edgeAccum -= step;
                            g_notch.edgeCoolUntil = now + 250;
                            break; // one skip per re-arm cycle
                        }
                        while (g_notch.edgeAccum <= -step) {
                            SendMediaCommand(0); // previous track
                            g_notch.edgeAccum += step;
                            g_notch.edgeCoolUntil = now + 250;
                            break;
                        }
                    }
                }
            }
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

    // Keep an active inline editor responsive while the notch is expanded.
    if ((g_notch.clipEditSearch || g_notch.clipEditAdd) && g_notch.hwnd) {
        InvalidateRect(g_notch.hwnd, nullptr, FALSE);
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
                      g_notch.animating ||
                      (g_notch.expanded && g_notch.music.hasSession && g_notch.music.playing) ||
                      (!g_notch.expanded && g_notch.music.playing &&
                       g_notch.music.hasSession && !g_notch.music.title.empty()) ||
                      (!g_notch.expanded && SoonestTimerIndex() >= 0) ||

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
        ClipItem& c = g_notch.clips[static_cast<size_t>(a.param)];
        bool copied = false;
        if (c.kind == 1) copied = CopyImageFileToClipboard(c.text);
        else if (c.kind == 2) copied = CopyFilesToClipboard({c.text});
        else copied = CopyTextToClipboard(c.text);
        if (copied) {
            g_notch.clipPreview = a.param;
            if (g_notch.hwnd) InvalidateRect(g_notch.hwnd, nullptr, FALSE);
        }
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

// Execute a deferred body/transport click (scheduled on button-up): at
// expiry, or immediately when forced (a fresh press landed elsewhere, so
// the pending click is a real single click whose slot is about to be
// reused). Body clicks restore the expanded state desired at click time
// (hover-peek may already have done it — then this is a no-op); transport
// clicks resolve against the current actions, falling back to the media
// command directly if the layout changed underneath.
void PumpPendingClick(bool force) {
    if (!g_notch.pendingClick) return;
    if (!force && GetTickCount64() < g_notch.pendingClickAt) return;
    int kind = g_notch.pendingKind;
    bool wantExpand = g_notch.pendingExpand;
    g_notch.pendingClick = false;
    g_notch.pendingKind = -1;
    if (kind >= 0) {
        for (int i = 0; i < static_cast<int>(g_notch.actions.size()); ++i) {
            if (g_notch.actions[static_cast<size_t>(i)].kind == kind) {
                HandleAction(i);
                return;
            }
        }
        SendMediaCommand(kind == A_Prev ? 0 : kind == A_Next ? 2 : 1);
        return;
    }
    if (wantExpand && !g_notch.expanded) {
        Expand(true);
    } else if (!wantExpand && g_notch.expanded) {
        g_notch.restCompact = true;
        g_notch.pinned = false;
        g_notch.pinnedOutsideSince = 0;
        Collapse();
    }
}


LRESULT CALLBACK NotchProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_CREATE: {
        g_notch.hwnd = hwnd;
        LoadNotchData();
        g_notch.serif = MakeLocalFont(hwnd, L"Segoe UI", 15, FW_SEMIBOLD);
        g_notch.calmBody = MakeLocalFont(hwnd, L"Segoe UI", 11, FW_NORMAL);
        g_notch.calmBodyBold = MakeLocalFont(hwnd, L"Segoe UI", 11, FW_SEMIBOLD);
        g_notch.calmMeta = MakeLocalFont(hwnd, L"Segoe UI", 10, FW_NORMAL);
        g_notch.calmMetaBold = MakeLocalFont(hwnd, L"Segoe UI", 10, FW_SEMIBOLD);
        g_notch.calmTime = MakeLocalFont(hwnd, L"Consolas", 10, FW_NORMAL);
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
        // Triple-click tail: swallow the click following a DBLCLK at the
        // same spot within the double-click interval.
        g_notch.pressSwallowed = false;
        if (g_notch.swallowUntil) {
            bool inWindow = GetTickCount64() <= g_notch.swallowUntil;
            g_notch.swallowUntil = 0;
            if (inWindow) {
                POINT cur{};
                GetCursorPos(&cur);
                int tolX = std::max(2, GetSystemMetrics(SM_CXDOUBLECLK) / 2);
                int tolY = std::max(2, GetSystemMetrics(SM_CYDOUBLECLK) / 2);
                if (std::abs(cur.x - g_notch.swallowPoint.x) <= tolX &&
                    std::abs(cur.y - g_notch.swallowPoint.y) <= tolY) {
                    g_notch.pressSwallowed = true;
                }
            }
        }
        // A fresh press far from a still-deferred click flushes that click
        // now (two fast single clicks at different spots); a press at the
        // same spot is the second half of a double-click — leave the
        // pending click for the imminent DBLCLK to cancel.
        if (g_notch.pendingClick && !g_notch.pressSwallowed) {
            POINT cur{};
            GetCursorPos(&cur);
            int tolX = std::max(2, GetSystemMetrics(SM_CXDOUBLECLK) / 2);
            int tolY = std::max(2, GetSystemMetrics(SM_CYDOUBLECLK) / 2);
            bool sameSpot = std::abs(cur.x - g_notch.pendingPoint.x) <= tolX &&
                            std::abs(cur.y - g_notch.pendingPoint.y) <= tolY;
            if (!sameSpot) PumpPendingClick(true);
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
            if (g_notch.pressSwallowed) {
                // Triple-click tail (see WM_LBUTTONDOWN): drop the
                // seek/action entirely instead of firing whatever the
                // recentered pill placed under the cursor.
                g_notch.scrubbing = false;
            } else if (g_notch.scrubbing) {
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
                    int kind = g_notch.actions[static_cast<size_t>(g_notch.pressAction)].kind;
                    if (kind == A_Prev || kind == A_Play || kind == A_Next) {
                        // Defer transport clicks past the double-click
                        // window: a second press at this spot turns the
                        // gesture into a double-click (center), which
                        // cancels this instead of pausing/skipping twice
                        // against the recentered layout. PumpPendingClick
                        // fires it when the window expires.
                        g_notch.pendingClick = true;
                        g_notch.pendingKind = kind;
                        g_notch.pendingClickAt = GetTickCount64() +
                            std::max(200u, GetDoubleClickTime());
                        GetCursorPos(&g_notch.pendingPoint);
                    } else {
                        HandleAction(g_notch.pressAction);
                    }
                }
            } else if (g_notch.pressHit == Hit::Body) {
                // Defer the body toggle the same way, remembering the
                // expanded state this click wants (hover-peek may reach
                // it first; PumpPendingClick then no-ops).
                g_notch.pendingClick = true;
                g_notch.pendingKind = -1;
                g_notch.pendingExpand = !g_notch.expanded;
                g_notch.pendingClickAt = GetTickCount64() +
                    std::max(200u, GetDoubleClickTime());
                GetCursorPos(&g_notch.pendingPoint);
            } else {
                HandleClick(g_notch.pressHit);
            }
            g_notch.pressActive = false;
            g_notch.pressAction = -1;
            g_notch.pressSwallowed = false;
            g_notch.clipDrag = false;
            g_notch.dragging = false;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }

    case WM_MOUSEWHEEL:
        return 0;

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
        // Double-click is the center gesture only: cancel the deferred
        // first click and the in-progress second press so neither
        // constituent click fires. (Previously the first click paused /
        // toggled immediately, this handler then jumped the pill to the
        // center mid-press, and the second button-up fired whatever
        // action the recentered layout had put under the cursor — e.g.
        // Next.) A third click right after (triple-click) is swallowed
        // via pressSwallowed on its button-down.
        g_notch.pendingClick = false;
        g_notch.pendingKind = -1;
        if (g_notch.pressActive) ReleaseCapture();
        g_notch.pressActive = false;
        g_notch.pressAction = -1;
        g_notch.pressHit = Hit::None;
        g_notch.scrubbing = false;
        g_notch.dragging = false;
        g_notch.clipDrag = false;
        POINT cur{};
        GetCursorPos(&cur);
        g_notch.swallowPoint = cur;
        g_notch.swallowUntil = GetTickCount64() +
            std::max(200u, GetDoubleClickTime());
        g_notch.posFrac = 0.5;
        PositionNotch(g_notch.curW, g_notch.curH);
        if (g_notch.appWindow) {
            PostMessageW(g_notch.appWindow, WM_APP_NOTCHMOVED, 500, 0);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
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
        if (g_notch.calmTime) { DeleteObject(g_notch.calmTime); g_notch.calmTime = nullptr; }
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
