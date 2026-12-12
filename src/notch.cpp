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
#include <winhttp.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <endpointvolume.h>

template <typename T>
struct ComPtr {
    T* p = nullptr;
    ComPtr() = default;
    explicit ComPtr(T* v) : p(v) {}
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
    ComPtr(ComPtr&& o) noexcept : p(o.p) { o.p = nullptr; }
    ComPtr& operator=(ComPtr&& o) noexcept {
        reset();
        p = o.p;
        o.p = nullptr;
        return *this;
    }
    ~ComPtr() { reset(); }
    void reset() {
        if (p) {
            p->Release();
            p = nullptr;
        }
    }
    T** out() { return &p; }
    T* operator->() const { return p; }
    explicit operator bool() const { return p != nullptr; }
    bool operator==(std::nullptr_t) const { return p == nullptr; }
};
using ComPtrSimpleAudioVolume = ComPtr<ISimpleAudioVolume>;
using ComPtrEndpointVolume = ComPtr<IAudioEndpointVolume>;

#if defined(_MSC_VER)
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Media.Control.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.Media.Capture.h>
#include <winrt/Windows.Media.MediaProperties.h>
#include <winrt/Windows.Graphics.Imaging.h>
#endif

#include <algorithm>
#include <atomic>
#include <map>
#include <propsys.h>
#include <propvarutil.h>
#include <functiondiscoverykeys_devpkey.h>
#include <cmath>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace {

constexpr wchar_t kNotchClass[] = L"KeyShortsNotch";
constexpr UINT_PTR kAnimTimer = 1;
constexpr UINT_PTR kPollTimer = 2;
constexpr UINT kNotchRefresh = WM_APP + 10;
constexpr UINT kNotchData = WM_APP + 11; // wParam: 0 generic, 1 agent, 2 agent-waiting
constexpr UINT kNotchInputDone = WM_APP + 12;
constexpr UINT kNotchAgents = WM_APP + 13;
constexpr wchar_t kInputClass[] = L"KeyShortsNotchInput";

// Expanded panel, logical (96-DPI) units.
constexpr int kPanelW = 680;
constexpr int kPanelH = 372; // max surface height; per-screen heights vary
constexpr int kCollapsedH = 34; // compact pill height: room for 24px artwork + type

constexpr COLORREF kPill = RGB(0x05, 0x06, 0x0A);
constexpr COLORREF kPillLight = RGB(0xF4, 0xF6, 0xFA);

// Expanded screens (WinFloat-style modules).
enum ScreenId {
    SCR_HOME = 0,
    SCR_MUSIC = 1,
    SCR_TIMER = 2,
    SCR_CLIP = 3,
    SCR_FILES = 4,
    SCR_PLAN = 5,
    SCR_WEATHER = 6,
    SCR_VOLUME = 7,
    SCR_AGENTS = 8,
    SCR_TRANSLATE = 9,
    SCR_CAMERA = 10,
    SCR_SHORTCUTS = 11,
    SCR_SETTINGS = 12,
    kScreenCount = 13,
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
    A_FileOpen,
    A_FileCopy,
    A_FileDel,
    A_TaskToggle,
    A_TaskDel,
    A_TaskAdd,
    A_NoteAdd,
    A_NoteDel,
    A_NoteCopy,
    A_EventAdd,
    A_EventDel,
    A_PlanTab,
    A_WeatherRefresh,
    A_WeatherCity,
    A_VolMaster,
    A_VolMute,
    A_VolSession,
    A_VolSessionMute,
    A_AgentOpen,
    A_AgentClear,
    A_TransInput,
    A_TransLang,
    A_TransCopy,
    A_CamToggle,
    A_CamCapture,
    A_HomeTile,
    A_SetToggle,
    A_SetCycle,
    A_OpenMain,
    A_Body,
    A_CopyAgentPrompt,
    A_ClipFilter,
    A_ClipSearch,
    A_ClipSearchClear,
    A_ClipAddText,
    A_FocusPreset,
    A_VolCapture,
    A_VolCaptureMute,
    A_GearMenu,
    A_MenuItem,
    A_HomeEditToggle,
    A_WidgetHide,
    A_WidgetLeft,
    A_WidgetRight,
    A_WidgetSize,
    A_WidgetShow,
    A_NavHome,
    A_NavMenu,
    A_HomePage,
    A_HomePageStep,
    A_ClipScrollTrack,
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

struct TaskItem {
    bool done = false;
    std::wstring text;
};

struct EventItem {
    SYSTEMTIME when{};
    std::wstring title;
};

struct ClipItem {
    int kind = 0; // 0 text, 1 image file, 2 file path(s)
    std::wstring text; // text content, image path, or first file path
    std::wstring extra; // second line info
    bool pinned = false;
    ULONGLONG tick = 0;
};

struct AgentItem {
    std::wstring agent;
    std::wstring status; // working, waiting, done, error
    std::wstring title;
    std::wstring message;
    ULONGLONG tick = 0;
};

struct VolSession {
    ComPtrSimpleAudioVolume volume;
    DWORD pid = 0;
    std::wstring name;
    bool muted = false;
    float level = 0.0f;
    HICON icon = nullptr;
};

// Home widgets: 0 tasks, 1 focus, 2 notepad, 3 events, 4 music, 5 clock,
// 6 weather, 7 agents. cols = 1 (half of page) or 2 (full width).
struct HomeWidgetCfg {
    int id = 0;
    bool enabled = true;
    int cols = 1;
};

struct NotchSettings {
    bool light = false;
    int perf = 0; // 0 Best, 1 Balanced, 2 Light, 3 Still
    int lang = 0;
    bool hideFullscreen = true;
    bool wClock = true;
    bool wWeather = true;
    bool wEvent = true;
    bool wMusic = true;
    std::wstring city; // empty = auto-detect by IP
};

enum class TimerState { Idle, Running, Paused, Done };

enum class Hit {
    None,
    Body,
    Prev,
    PlayPause,
    Next,
    Progress,
    Dot0,
    Dot1,
    Chip0,
    Chip1,
    Chip2,
    Chip3,
    Chip4,
    TimerPause,
    TimerCancel,
    TimerDismiss,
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

    HFONT bigTime = nullptr;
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
    HFONT serifBig = nullptr;
    HFONT serifSmall = nullptr;
    // Calm UI family (Calibri) used across the island.
    HFONT calmBody = nullptr;
    HFONT calmBodyBold = nullptr;
    HFONT calmMeta = nullptr;
    HFONT calmMetaBold = nullptr;
    HFONT calmWord = nullptr;
    int clipFilter = 0; // 0 all, 1 pinned, 2 text, 3 images, 4 files
    std::wstring clipSearch;
    ULONGLONG clipToastUntil = 0;
    std::wstring outputDevice;
    std::vector<HomeWidgetCfg> homeWidgets = {{0, true, 1}, {1, true, 1}, {2, true, 1}, {3, true, 1},
                                              {8, true, 1}, {4, false, 1}, {5, false, 1}, {6, false, 1}, {7, false, 1}};
    bool homeEdit = false;
    int homeView = 0; // 0 widgets, 1 all-menus launcher
    int homePage = 0;
    int clipMaxScroll = 0;
    bool menuOpen = false;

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

    std::vector<TaskItem> tasks;
    std::vector<std::wstring> notes;
    std::vector<EventItem> events;
    std::vector<ClipItem> clips;
    std::vector<std::wstring> fileTray;
    std::vector<AgentItem> agents;

    NotchSettings settings;
    bool userHidden = false;
    bool fsHidden = false;

    int timerMode = 0; // 0 countdowns, 1 stopwatch, 2 focus, 3 alarms
    int planTab = 0; // 0 tasks, 1 notes, 2 events

    int clipScroll = 0;
    int clipPreview = -1; // clips index shown in the clipboard viewer
    bool clipEditSearch = false; // inline editing in the search pill
    bool clipEditAdd = false;    // inline editing in the preview tile
    std::wstring clipEditText;
    std::wstring clipEditSaved;
    int clipEditCaret = 0;
    int fileScroll = 0;
    int planScroll = 0;
    int agentScroll = 0;
    int volScroll = 0;

    // Weather.
    bool weatherLoading = false;
    bool weatherTried = false;
    ULONGLONG weatherAt = 0;
    std::wstring weatherCity;
    double weatherTemp = 0;
    int weatherCode = -1;
    double weatherWind = 0;
    bool weatherDay = true;
    std::wstring weatherSummary;

    // Volume (WASAPI).
    ComPtrEndpointVolume masterVol;
    ComPtrEndpointVolume captureVol;
    std::wstring inputDevice;
    std::vector<VolSession> volSessions;
    bool volLoaded = false;
    int volDragKind = 0; // 0 none, 1 master, 2 session
    int volDragIndex = -1;

    // Translation.
    std::wstring transInput;
    std::wstring transOutput;
    int transLang = 0; // index into target languages
    bool transLoading = false;

    // Camera.
    bool camRunning = false;
    bool camBusy = false;
    Gdiplus::Bitmap* camFrame = nullptr;
    std::wstring camError;

    // Agents server.
    bool agentsServerOn = false;

    std::vector<ActionRect> actions;
    int hoverAction = -1;
    int pressAction = -1;
    RECT tabRects[kScreenCount]{};

    int screen = SCR_HOME; // startup screen: narrow song home (not wide music)
    int transFrom = 0;
    ULONGLONG transStart = 0;
    bool transitioning = false;
    double dotsAlpha = 0.0;
    int tipIndex = -1;
    ULONGLONG tipSince = 0;
    RECT dotRects[2]{};
    RECT chipRects[5]{};
    RECT timerPauseRect{};
    RECT timerCancelRect{};
    RECT timerDismissRect{};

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

    RECT prevRect{};
    RECT playRect{};
    RECT nextRect{};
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
void RefreshVolumeSessions();

// ---------------------------------------------------------------------------
// i18n: screen names + a few shared labels in 12 languages.
// Word ids: 0 Home 1 Music 2 Timer 3 Clipboard 4 Files 5 Plan 6 Weather
// 7 Volume 8 Agents 9 Translate 10 Camera 11 Shortcuts 12 Settings
// 13 Tasks 14 Notes 15 Events 16 Add
struct LangDef {
    const wchar_t* name;
    const wchar_t* words[18];
};
const LangDef kLangs[] = {
    {L"English", {L"Home", L"Music", L"Timer", L"Clipboard", L"Files", L"Plan", L"Weather", L"Volume", L"Agents", L"Translate", L"Camera", L"Shortcuts", L"Settings", L"Tasks", L"Notes", L"Events", L"Add", L"All"}},
    {L"Español", {L"Inicio", L"Música", L"Temporizador", L"Portapapeles", L"Archivos", L"Plan", L"Clima", L"Volumen", L"Agentes", L"Traducir", L"Cámara", L"Accesos", L"Ajustes", L"Tareas", L"Notas", L"Eventos", L"Añadir", L"Todos"}},
    {L"Français", {L"Accueil", L"Musique", L"Minuteur", L"Presse-papiers", L"Fichiers", L"Plan", L"Météo", L"Volume", L"Agents", L"Traduire", L"Caméra", L"Raccourcis", L"Réglages", L"Tâches", L"Notes", L"Événements", L"Ajouter", L"Tout"}},
    {L"Deutsch", {L"Start", L"Musik", L"Timer", L"Zwischenablage", L"Dateien", L"Plan", L"Wetter", L"Lautstärke", L"Agenten", L"Übersetzen", L"Kamera", L"Tastatur", L"Einstellungen", L"Aufgaben", L"Notizen", L"Termine", L"Hinzufügen", L"Alle"}},
    {L"Italiano", {L"Home", L"Musica", L"Timer", L"Appunti", L"File", L"Piano", L"Meteo", L"Volume", L"Agenti", L"Traduci", L"Fotocamera", L"Scorciatoie", L"Impostazioni", L"Attività", L"Note", L"Eventi", L"Aggiungi", L"Tutti"}},
    {L"Português", {L"Início", L"Música", L"Temporizador", L"Área de transferência", L"Ficheiros", L"Plano", L"Tempo", L"Volume", L"Agentes", L"Traduzir", L"Câmara", L"Atalhos", L"Definições", L"Tarefas", L"Notas", L"Eventos", L"Adicionar", L"Todos"}},
    {L"हिन्दी", {L"होम", L"संगीत", L"टाइमर", L"क्लिपबोर्ड", L"फ़ाइलें", L"योजना", L"मौसम", L"वॉल्यूम", L"एजेंट", L"अनुवाद", L"कैमरा", L"शॉर्टकट", L"सेटिंग्स", L"कार्य", L"नोट्स", L"इवेंट", L"जोड़ें", L"सभी"}},
    {L"日本語", {L"ホーム", L"音楽", L"タイマー", L"クリップボード", L"ファイル", L"プラン", L"天気", L"音量", L"エージェント", L"翻訳", L"カメラ", L"ショートカット", L"設定", L"タスク", L"メモ", L"予定", L"追加", L"すべて"}},
    {L"한국어", {L"홈", L"음악", L"타이머", L"클립보드", L"파일", L"계획", L"날씨", L"볼륨", L"에이전트", L"번역", L"카메라", L"바로 가기", L"설정", L"할 일", L"메모", L"일정", L"추가", L"모두"}},
    {L"中文", {L"主页", L"音乐", L"计时器", L"剪贴板", L"文件", L"计划", L"天气", L"音量", L"智能体", L"翻译", L"相机", L"快捷键", L"设置", L"任务", L"笔记", L"日程", L"添加", L"全部"}},
    {L"Русский", {L"Главная", L"Музыка", L"Таймер", L"Буфер обмена", L"Файлы", L"План", L"Погода", L"Громкость", L"Агенты", L"Перевод", L"Камера", L"Сочетания", L"Настройки", L"Задачи", L"Заметки", L"События", L"Добавить", L"Все"}},
    {L"العربية", {L"الرئيسية", L"الموسيقى", L"المؤقّت", L"الحافظة", L"الملفات", L"الخطة", L"الطقس", L"الصوت", L"الوكلاء", L"الترجمة", L"الكاميرا", L"الاختصارات", L"الإعدادات", L"المهام", L"الملاحظات", L"الأحداث", L"إضافة", L"الكل"}},
};
constexpr int kLangCount = static_cast<int>(sizeof(kLangs) / sizeof(kLangs[0]));

const wchar_t* TrWord(int id) {
    int lang = g_notch.settings.lang;
    if (lang < 0 || lang >= kLangCount) lang = 0;
    if (id < 0 || id > 17) id = 0;
    return kLangs[lang].words[id];
}

const wchar_t* ScreenName(int screen) {
    if (screen < 0 || screen >= kScreenCount) screen = 0;
    return TrWord(screen); // word ids 0..12 align with ScreenId
}

void ApplyPalette() {
    NotchSettings& s = g_notch.settings;
    if (s.light) {
        g_notch.cText = RGB(0x14, 0x1B, 0x2A);
        g_notch.cSecondary = RGB(0x45, 0x52, 0x68);
        g_notch.cMuted = RGB(0x74, 0x80, 0x94);
        g_notch.cRaised = RGB(0xE3, 0xE8, 0xF1);
        g_notch.cRaisedHover = RGB(0xD3, 0xDB, 0xE8);
        g_notch.cHairline = RGB(0xC2, 0xCB, 0xDA);
        g_notch.cPillTop = kPillLight;
        g_notch.cPillBottom = RGB(0xE8, 0xEC, 0xF4);
        g_notch.cTipBg = RGB(0xFF, 0xFF, 0xFF);
    } else {
        g_notch.cText = RGB(0xFF, 0xFF, 0xFF);
        g_notch.cSecondary = RGB(0xA8, 0xA8, 0xA8);
        g_notch.cMuted = RGB(0x76, 0x76, 0x76);
        g_notch.cRaised = RGB(0x14, 0x14, 0x14);
        g_notch.cRaisedHover = RGB(0x1F, 0x1F, 0x1F);
        g_notch.cHairline = RGB(0x26, 0x26, 0x26);
        g_notch.cPillTop = RGB(0, 0, 0);
        g_notch.cPillBottom = RGB(0, 0, 0);
        g_notch.cTipBg = RGB(0x1C, 0x1C, 0x1E);
    }
}

void ApplyPerfTimer() {
    if (!g_notch.hwnd) return;
    UINT interval = 10;
    if (g_notch.settings.perf == 1) interval = 16;
    else if (g_notch.settings.perf == 2) interval = 33;
    else if (g_notch.settings.perf == 3) interval = 50;
    SetTimer(g_notch.hwnd, 1, interval, nullptr); // kAnimTimer == 1
}

// ---------------------------------------------------------------------------
// Persistence (notch_data.txt beside config.ini)
std::wstring NotchDataPath() {
    return AppDataDir() + L"\\notch_data.txt";
}

void SaveNotchData() {
    std::wstring out;
    NotchSettings& s = g_notch.settings;
    out += L"set.light=" + std::wstring(s.light ? L"1" : L"0") + L"\n";
    out += L"set.perf=" + std::to_wstring(s.perf) + L"\n";
    out += L"set.lang=" + std::to_wstring(s.lang) + L"\n";
    out += L"set.hidefs=" + std::wstring(s.hideFullscreen ? L"1" : L"0") + L"\n";
    out += L"set.widgets=" + std::to_wstring((s.wClock ? 1 : 0) | (s.wWeather ? 2 : 0) |
                                             (s.wEvent ? 4 : 0) | (s.wMusic ? 8 : 0)) +
           L"\n";
    out += L"set.city=" + EscapeValue(s.city) + L"\n";
    for (auto& t : g_notch.tasks) {
        out += L"task=" + std::wstring(t.done ? L"1|" : L"0|") + EscapeValue(t.text) + L"\n";
    }
    for (auto& n : g_notch.notes) out += L"note=" + EscapeValue(n) + L"\n";
    for (auto& e : g_notch.events) {
        wchar_t buf[64]{};
        swprintf_s(buf, L"event=%04d-%02d-%02d %02d:%02d|", e.when.wYear, e.when.wMonth,
                   e.when.wDay, e.when.wHour, e.when.wMinute);
        out += buf;
        out += EscapeValue(e.title) + L"\n";
    }
    for (auto& a : g_notch.alarms) {
        out += L"alarm=" + std::to_wstring(a.hour) + L":" + std::to_wstring(a.minute) +
               L":" + (a.enabled ? L"1" : L"0") + L"\n";
    }
    for (auto& c : g_notch.clips) {
        out += L"clip=" + std::to_wstring(c.kind) + L":" + (c.pinned ? L"1" : L"0") + L"|" +
               EscapeValue(c.text) + L"|" + EscapeValue(c.extra) + L"\n";
    }
    for (auto& f : g_notch.fileTray) out += L"file=" + EscapeValue(f) + L"\n";
    for (auto& w : g_notch.homeWidgets) {
        out += L"widget=" + std::to_wstring(w.id) + L":" + (w.enabled ? L"1" : L"0") + L":" +
               std::to_wstring(w.cols) + L"\n";
    }
    EnsureDir(AppDataDir());
    WriteTextFileAtomic(NotchDataPath(), out);
}

void LoadNotchData() {
    std::wstring text;
    if (!ReadTextFile(NotchDataPath(), &text)) return;
    std::vector<HomeWidgetCfg> loadedWidgets;
    bool sawWidget = false;
    for (auto& line : SplitLines(text)) {
        if (line.rfind(L"set.light=", 0) == 0) {
            g_notch.settings.light = line.size() > 10 && line[10] == L'1';
        } else if (line.rfind(L"set.perf=", 0) == 0) {
            g_notch.settings.perf = std::clamp(_wtoi(line.c_str() + 9), 0, 3);
        } else if (line.rfind(L"set.lang=", 0) == 0) {
            g_notch.settings.lang = std::clamp(_wtoi(line.c_str() + 9), 0, kLangCount - 1);
        } else if (line.rfind(L"set.hidefs=", 0) == 0) {
            g_notch.settings.hideFullscreen = line.size() > 11 && line[11] == L'1';
        } else if (line.rfind(L"set.widgets=", 0) == 0) {
            int bits = _wtoi(line.c_str() + 12);
            g_notch.settings.wClock = (bits & 1) != 0;
            g_notch.settings.wWeather = (bits & 2) != 0;
            g_notch.settings.wEvent = (bits & 4) != 0;
            g_notch.settings.wMusic = (bits & 8) != 0;
        } else if (line.rfind(L"set.city=", 0) == 0) {
            g_notch.settings.city = UnescapeValue(line.substr(9));
        } else if (line.rfind(L"task=", 0) == 0) {
            TaskItem t;
            t.done = line.size() > 5 && line[5] == L'1';
            size_t bar = line.find(L'|', 5);
            t.text = UnescapeValue(bar == std::wstring::npos ? line.substr(5) : line.substr(bar + 1));
            if (!t.text.empty()) g_notch.tasks.push_back(std::move(t));
        } else if (line.rfind(L"note=", 0) == 0) {
            std::wstring n = UnescapeValue(line.substr(5));
            if (!n.empty()) g_notch.notes.push_back(std::move(n));
        } else if (line.rfind(L"event=", 0) == 0) {
            EventItem e{};
            int y = 0, mo = 0, d = 0, h = 0, mi = 0;
            if (swscanf_s(line.c_str() + 6, L"%d-%d-%d %d:%d|", &y, &mo, &d, &h, &mi) == 5) {
                size_t bar = line.find(L'|', 6);
                e.when.wYear = static_cast<WORD>(y);
                e.when.wMonth = static_cast<WORD>(mo);
                e.when.wDay = static_cast<WORD>(d);
                e.when.wHour = static_cast<WORD>(h);
                e.when.wMinute = static_cast<WORD>(mi);
                e.title = bar == std::wstring::npos ? L"" : UnescapeValue(line.substr(bar + 1));
                if (!e.title.empty()) g_notch.events.push_back(std::move(e));
            }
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
                if (!c.text.empty() && c.kind != 1) g_notch.clips.push_back(std::move(c));
                else if (c.kind == 1 && !c.text.empty()) g_notch.clips.push_back(std::move(c));
            }
        } else if (line.rfind(L"file=", 0) == 0) {
            std::wstring f = UnescapeValue(line.substr(5));
            if (!f.empty()) g_notch.fileTray.push_back(std::move(f));
        } else if (line.rfind(L"widget=", 0) == 0) {
            HomeWidgetCfg w;
            int en = 1, cols = 1;
            if (swscanf_s(line.c_str() + 7, L"%d:%d:%d", &w.id, &en, &cols) == 3) {
                w.enabled = en != 0;
                w.cols = std::clamp(cols, 1, 2);
                loadedWidgets.push_back(w);
                sawWidget = true;
            }
        }
    }
    if (sawWidget) {
        std::vector<HomeWidgetCfg> merged;
        for (auto& w : loadedWidgets) {
            bool dup = false;
            for (auto& m : merged) if (m.id == w.id) dup = true;
            if (!dup) merged.push_back(w);
        }
        for (int id = 0; id < 9; ++id) {
            bool present = false;
            for (auto& m : merged) if (m.id == id) present = true;
            if (!present) merged.push_back(HomeWidgetCfg{id, id < 4 || id == 8, 1});
        }
        g_notch.homeWidgets = std::move(merged);
    }
}

// ---------------------------------------------------------------------------
// HTTP + tiny JSON helpers (no external deps; works off the main thread)
std::string UrlEncode(const std::wstring& value) {
    std::string utf8 = WideToUtf8(value);
    const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : utf8) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += hex[(c >> 4) & 0xF];
            out += hex[c & 0xF];
        }
    }
    return out;
}

bool HttpGetAccess(const std::wstring& url, std::string* out, DWORD accessType) {
    URL_COMPONENTSW parts{};
    parts.dwStructSize = sizeof(parts);
    wchar_t scheme[32] = {};
    wchar_t host[256] = {};
    wchar_t path[2048] = {};
    parts.lpszScheme = scheme;
    parts.dwSchemeLength = 32;
    parts.lpszHostName = host;
    parts.dwHostNameLength = 256;
    parts.lpszUrlPath = path;
    parts.dwUrlPathLength = 2048;
    if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &parts)) return false;
    HINTERNET session = WinHttpOpen(L"KeyShortsNotch/1.0", accessType,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return false;
    HINTERNET connect = WinHttpConnect(session, host, parts.nPort, 0);
    HINTERNET request = nullptr;
    if (connect) {
        request = WinHttpOpenRequest(connect, L"GET", path, nullptr, WINHTTP_NO_REFERER,
                                     WINHTTP_DEFAULT_ACCEPT_TYPES,
                                     parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0);
    }
    bool ok = false;
    if (request) {
        WinHttpSetTimeouts(request, 4000, 4000, 8000, 8000);
        if (WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(request, nullptr)) {
            DWORD status = 0;
            DWORD len = sizeof(status);
            WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &status, &len, WINHTTP_NO_HEADER_INDEX);
            if (status >= 200 && status < 300) {
                ok = true;
                for (;;) {
                    DWORD avail = 0;
                    if (!WinHttpQueryDataAvailable(request, &avail) || avail == 0) break;
                    std::string chunk(avail, '\0');
                    DWORD read = 0;
                    if (!WinHttpReadData(request, chunk.data(), avail, &read)) break;
                    chunk.resize(read);
                    out->append(chunk);
                    if (out->size() > 1024 * 1024) break;
                }
            }
        }
    }
    if (request) WinHttpCloseHandle(request);
    if (connect) WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return ok;
}

bool HttpGet(const std::wstring& url, std::string* out) {
    out->clear();
    if (HttpGetAccess(url, out, WINHTTP_ACCESS_TYPE_NO_PROXY)) return true;
    out->clear();
    return HttpGetAccess(url, out, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY);
}

std::wstring JsonDecodeString(const std::string& raw) {
    std::wstring out;
    for (size_t i = 0; i < raw.size();) {
        unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c == '\\' && i + 1 < raw.size()) {
            char e = raw[i + 1];
            if (e == 'n') { out += L'\n'; i += 2; continue; }
            if (e == 't') { out += L'\t'; i += 2; continue; }
            if (e == 'r') { out += L'\r'; i += 2; continue; }
            if (e == 'u' && i + 5 < raw.size()) {
                auto hexv = [](char h) {
                    if (h >= '0' && h <= '9') return h - '0';
                    if (h >= 'a' && h <= 'f') return h - 'a' + 10;
                    if (h >= 'A' && h <= 'F') return h - 'A' + 10;
                    return 0;
                };
                unsigned code = (hexv(raw[i + 2]) << 12) | (hexv(raw[i + 3]) << 8) |
                                  (hexv(raw[i + 4]) << 4) | hexv(raw[i + 5]);
                i += 6;
                if (code >= 0xD800 && code <= 0xDBFF && i + 5 < raw.size() && raw[i] == '\\' && raw[i + 1] == 'u') {
                    unsigned lo = (hexv(raw[i + 2]) << 12) | (hexv(raw[i + 3]) << 8) |
                                  (hexv(raw[i + 4]) << 4) | hexv(raw[i + 5]);
                    if (lo >= 0xDC00 && lo <= 0xDFFF) {
                        code = 0x10000 + ((code - 0xD800) << 10) + (lo - 0xDC00);
                        i += 6;
                    }
                }
                if (code < 0x10000 || code > 0x10FFFF) {
                    out += static_cast<wchar_t>(code);
                } else {
                    code -= 0x10000;
                    out += static_cast<wchar_t>(0xD800 + (code >> 10));
                    out += static_cast<wchar_t>(0xDC00 + (code & 0x3FF));
                }
                continue;
            }
            out += static_cast<wchar_t>(static_cast<unsigned char>(e));
            i += 2;
            continue;
        }
        if (c < 0x80) {
            out += static_cast<wchar_t>(c);
            ++i;
        } else {
            size_t start = i;
            int need = (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 1;
            while (i < raw.size() && i - start < static_cast<size_t>(need)) ++i;
            out += Utf8ToWide(raw.substr(start, i - start));
        }
    }
    return out;
}

bool JsonStringField(const std::string& json, const char* key, std::wstring* out) {
    std::string needle = std::string("\"") + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < json.size() && isspace(static_cast<unsigned char>(json[pos]))) ++pos;
    if (pos >= json.size() || json[pos] != '"') return false;
    ++pos;
    std::string raw;
    for (; pos < json.size(); ++pos) {
        char c = json[pos];
        if (c == '\\' && pos + 1 < json.size()) {
            raw += c;
            raw += json[pos + 1];
            ++pos;
            continue;
        }
        if (c == '"') break;
        raw += c;
    }
    *out = JsonDecodeString(raw);
    return true;
}

bool JsonNumberField(const std::string& json, const char* key, double* out) {
    std::string needle = std::string("\"") + key + "\"";
    size_t search = 0;
    while (search < json.size()) {
        size_t pos = json.find(needle, search);
        if (pos == std::string::npos) return false;
        pos = json.find(':', pos + needle.size());
        if (pos == std::string::npos) return false;
        ++pos;
        while (pos < json.size() && isspace(static_cast<unsigned char>(json[pos]))) ++pos;
        size_t start = pos;
        if (pos < json.size() && json[pos] == '-') ++pos;
        size_t digitsStart = pos;
        while (pos < json.size() && (isdigit(static_cast<unsigned char>(json[pos])) || json[pos] == '.' ||
                                     json[pos] == 'e' || json[pos] == 'E' || json[pos] == '+' || json[pos] == '-')) {
            ++pos;
        }
        if (pos > digitsStart) {
            *out = strtod(json.substr(start, pos - start).c_str(), nullptr);
            return true;
        }
        // Non-numeric occurrence (e.g. a units descriptor) — keep searching.
        search = pos > start ? pos : start + 1;
    }
    return false;
}

void PostNotchData(WPARAM kind) {
    if (g_notch.hwnd) PostMessageW(g_notch.hwnd, kNotchData, kind, 0);
}

std::mutex g_weatherMutex;
std::wstring g_weatherCityOut, g_weatherSummaryOut;
double g_weatherTempOut = 0, g_weatherWindOut = 0;
int g_weatherCodeOut = -1;
bool g_weatherDayOut = true, g_weatherOkOut = false;

// --- Weather (Open-Meteo, free no key; IP geolocation by ip-api) ----------
const wchar_t* WeatherConditionName(int code) {
    if (code < 0) return L"";
    if (code == 0) return L"Clear";
    if (code <= 2) return L"Partly cloudy";
    if (code == 3) return L"Overcast";
    if (code == 45 || code == 48) return L"Fog";
    if (code >= 51 && code <= 57) return L"Drizzle";
    if ((code >= 61 && code <= 67) || (code >= 80 && code <= 82)) return L"Rain";
    if (code >= 71 && code <= 77) return L"Snow";
    if (code >= 95) return L"Thunderstorm";
    return L"Cloudy";
}

void StartWeatherFetchIfNeeded(bool force) {
    ULONGLONG now = GetTickCount64();
    if (g_notch.weatherLoading) return;
    if (!force && g_notch.weatherTried && now - g_notch.weatherAt < 30ULL * 60 * 1000) return;
    g_notch.weatherLoading = true;
    std::wstring city = g_notch.settings.city;
    std::thread([city]() {
        double lat = 0, lon = 0;
        std::wstring foundCity;
        bool havePos = false;
        if (!city.empty()) {
            std::string geo;
            std::string url = "https://geocoding-api.open-meteo.com/v1/search?name=" +
                              UrlEncode(city) + "&count=1&language=en";
            if (HttpGet(Utf8ToWide(url), &geo)) {
                havePos = JsonNumberField(geo, "latitude", &lat) &&
                          JsonNumberField(geo, "longitude", &lon);
                JsonStringField(geo, "name", &foundCity);
                if (foundCity.empty()) foundCity = city;
            }
        } else {
            std::string loc;
            if (HttpGet(L"http://ip-api.com/json/?fields=status,city,lat,lon", &loc)) {
                JsonNumberField(loc, "lat", &lat);
                JsonNumberField(loc, "lon", &lon);
                JsonStringField(loc, "city", &foundCity);
                havePos = lat != 0 || lon != 0;
            }
        }
        double temp = 0, wind = 0, codeD = -1, isDay = 1;
        if (havePos) {
            wchar_t buf[256]{};
            swprintf_s(buf, L"https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f&current_weather=true&timezone=auto",
                       lat, lon);
            std::string wx;
            if (HttpGet(buf, &wx)) {
                JsonNumberField(wx, "temperature", &temp);
                JsonNumberField(wx, "weathercode", &codeD);
                JsonNumberField(wx, "windspeed", &wind);
                JsonNumberField(wx, "is_day", &isDay);
            }
        }
        {
            std::lock_guard<std::mutex> lock(g_weatherMutex);
            g_weatherCityOut = foundCity;
            g_weatherTempOut = temp;
            g_weatherWindOut = wind;
            g_weatherCodeOut = static_cast<int>(codeD);
            g_weatherDayOut = isDay != 0;
            g_weatherOkOut = havePos && codeD >= 0;
            wchar_t sb[256]{};
            if (havePos && codeD >= 0) {
                swprintf_s(sb, L"%.1f°C · %s · wind %.0f km/h", temp,
                           WeatherConditionName(static_cast<int>(codeD)), wind);
            }
            g_weatherSummaryOut = sb;
        }
        PostNotchData(4);
    }).detach();
}


// --- Translation (MyMemory, free no key) -----------------------------------
const wchar_t* kTransTargets[] = {L"es", L"fr", L"de", L"it", L"pt", L"hi", L"ja", L"ko", L"zh", L"ru", L"ar"};
const wchar_t* kTransTargetNames[] = {L"Español", L"Français", L"Deutsch", L"Italiano", L"Português",
                                      L"हिन्दी", L"日本語", L"한국어", L"中文", L"Русский", L"العربية"};
constexpr int kTransCount = 11;
std::mutex g_transMutex;
std::wstring g_transOut;
bool g_transOk = false;

void StartTranslateFetch(const std::wstring& input) {
    if (g_notch.transLoading) return;
    g_notch.transLoading = true;
    g_notch.transOutput = L"Translating…";
    int idx = std::clamp(g_notch.transLang, 0, kTransCount - 1);
    std::wstring target = kTransTargets[idx];
    std::thread([input, target]() {
        std::wstring q = input.size() > 480 ? input.substr(0, 480) : input;
        std::string url = "https://api.mymemory.translated.net/get?q=" + UrlEncode(q) +
                          "&langpair=en|" + WideToUtf8(target);
        std::string body;
        std::wstring out;
        bool ok = false;
        if (HttpGet(Utf8ToWide(url), &body)) {
            ok = JsonStringField(body, "translatedText", &out);
        }
        {
            std::lock_guard<std::mutex> lock(g_transMutex);
            g_transOut = ok ? out : L"(translation failed — check connection)";
            g_transOk = ok;
        }
        PostNotchData(5);
    }).detach();
}

// --- Coding agents: tiny local HTTP server on 127.0.0.1:47831 -------------
// POST /agent  {"agent":"Claude Code","status":"waiting","title":"...","message":"..."}
// status: working | waiting | done | error   (waiting auto-opens the island)
std::mutex g_agentMutex;
AgentItem g_pendingAgent;
bool g_hasPendingAgent = false;

void StartAgentsServer() {
    if (g_notch.agentsServerOn) return;
    g_notch.agentsServerOn = true;
    std::thread([]() {
        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return;
        SOCKET listener = INVALID_SOCKET;
        for (int port = 47831; port < 47841 && listener == INVALID_SOCKET; ++port) {
            listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (listener == INVALID_SOCKET) break;
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            addr.sin_port = htons(static_cast<u_short>(port));
            if (bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
                listen(listener, 8) != 0) {
                closesocket(listener);
                listener = INVALID_SOCKET;
            }
        }
        if (listener == INVALID_SOCKET) return;
        for (;;) {
            SOCKET client = accept(listener, nullptr, nullptr);
            if (client == INVALID_SOCKET) break;
            std::string req;
            char buf[4096]{};
            int n = 0;
            ULONGLONG deadline = GetTickCount64() + 3000;
            while (GetTickCount64() < deadline &&
                   (n = recv(client, buf, sizeof(buf), 0)) > 0) {
                req.append(buf, buf + n);
                if (req.find("\r\n\r\n") != std::string::npos &&
                    req.find("Content-Length:") == std::string::npos) break;
                size_t hdrEnd = req.find("\r\n\r\n");
                if (hdrEnd != std::string::npos) {
                    // crude content-length check
                    size_t cl = req.find("Content-Length:");
                    if (cl != std::string::npos) {
                        long want = atol(req.c_str() + cl + 15);
                        if (static_cast<long>(req.size() - hdrEnd - 4) >= want) break;
                    }
                }
                if (req.size() > 65536) break;
            }
            AgentItem item;
            item.tick = GetTickCount64();
            JsonStringField(req, "agent", &item.agent);
            JsonStringField(req, "status", &item.status);
            JsonStringField(req, "title", &item.title);
            JsonStringField(req, "message", &item.message);
            if (item.agent.empty()) item.agent = L"Agent";
            if (item.status.empty()) item.status = L"working";
            {
                std::lock_guard<std::mutex> lock(g_agentMutex);
                g_pendingAgent = item;
                g_hasPendingAgent = true;
            }
            const char* resp = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
            send(client, resp, static_cast<int>(strlen(resp)), 0);
            closesocket(client);
            bool waiting = item.status.find(L"wait") != std::wstring::npos ||
                           item.status.find(L"permission") != std::wstring::npos ||
                           item.status.find(L"need") != std::wstring::npos;
            PostNotchData(waiting ? 2 : 1);
        }
    }).detach();
}


// --- Volume mixer (WASAPI) --------------------------------------------------
std::wstring ProcessPathOf(DWORD pid) {
    if (pid == 0) return {};
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) return {};
    wchar_t path[1024]{};
    DWORD len = 1024;
    std::wstring out;
    if (QueryFullProcessImageNameW(proc, 0, path, &len)) out = path;
    CloseHandle(proc);
    return out;
}

std::wstring ProcessNameOf(DWORD pid) {
    if (pid == 0) return L"System sounds";
    std::wstring path = ProcessPathOf(pid);
    if (path.empty()) return L"App " + std::to_wstring(pid);
    return FileNameOf(path);
}

std::wstring DeviceFriendlyName(IMMDevice* device) {
    ComPtr<IPropertyStore> store;
    if (!device || FAILED(device->OpenPropertyStore(STGM_READ, store.out()))) return {};
    PROPVARIANT pv{};
    if (FAILED(store->GetValue(PKEY_Device_FriendlyName, &pv))) return {};
    std::wstring out;
    if (pv.vt == VT_LPWSTR) {
        PCWSTR str = PropVariantToStringWithDefault(pv, L"");
        if (str) out = str;
    }
    PropVariantClear(&pv);
    return out;
}

void RefreshVolumeSessions() {
    g_notch.volSessions.clear();
    g_notch.volLoaded = true;
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(enumerator.out())))) {
        return;
    }
    ComPtr<IMMDevice> device;
    if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, device.out()))) return;
    ComPtrEndpointVolume master;
    if (SUCCEEDED(device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                                   reinterpret_cast<void**>(master.out())))) {
        g_notch.masterVol = std::move(master);
    }
    g_notch.outputDevice = DeviceFriendlyName(device.p);
    {
        ComPtr<IMMDevice> captureDevice;
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eCapture, eMultimedia, captureDevice.out()))) {
            ComPtrEndpointVolume capture;
            if (SUCCEEDED(captureDevice->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                                                  reinterpret_cast<void**>(capture.out())))) {
                g_notch.captureVol = std::move(capture);
            }
            g_notch.inputDevice = DeviceFriendlyName(captureDevice.p);
        }
    }
    ComPtr<IAudioSessionManager2> manager;
    if (FAILED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                reinterpret_cast<void**>(manager.out())))) {
        return;
    }
    ComPtr<IAudioSessionEnumerator> sessions;
    if (FAILED(manager->GetSessionEnumerator(sessions.out()))) return;
    int count = 0;
    if (FAILED(sessions->GetCount(&count))) return;
    for (int i = 0; i < count; ++i) {
        ComPtr<IAudioSessionControl> control;
        if (FAILED(sessions->GetSession(i, control.out()))) continue;
        ComPtr<IAudioSessionControl2> control2;
        if (FAILED(control->QueryInterface(__uuidof(IAudioSessionControl2),
                                           reinterpret_cast<void**>(control2.out())))) {
            continue;
        }
        DWORD pid = 0;
        control2->GetProcessId(&pid);
        ComPtrSimpleAudioVolume vol;
        if (FAILED(control->QueryInterface(__uuidof(ISimpleAudioVolume),
                                           reinterpret_cast<void**>(vol.out())))) {
            continue;
        }
        VolSession vs;
        vs.pid = pid;
        vs.name = ProcessNameOf(pid);
        {
            std::wstring path = ProcessPathOf(pid);
            if (!path.empty()) {
                SHFILEINFOW info{};
                if (SHGetFileInfoW(path.c_str(), 0, &info, sizeof(info),
                                   SHGFI_ICON | SHGFI_SMALLICON)) {
                    vs.icon = info.hIcon;
                }
            }
        }
        vs.volume = std::move(vol);
        vs.volume->GetMasterVolume(&vs.level);
        BOOL muted = FALSE;
        vs.volume->GetMute(&muted);
        vs.muted = muted != FALSE;
        g_notch.volSessions.push_back(std::move(vs));
    }
    std::sort(g_notch.volSessions.begin(), g_notch.volSessions.end(),
              [](const VolSession& a, const VolSession& b) { return a.name < b.name; });
}

// --- Text input popup --------------------------------------------------------
enum InputKind {
    IN_TASK = 0,
    IN_NOTE = 1,
    IN_EVENT = 2,
    IN_ALARM = 3,
    IN_TIMER_CUSTOM = 4,
    IN_WEATHER_CITY = 5,
    IN_TRANSLATE = 6,
    IN_CLIP_SEARCH = 7,
    IN_CLIP_TEXT = 8,
};

int g_inputKind = IN_TASK;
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
        theme::FillSolid(dc, rc, g_notch.settings.light ? RGB(0xFF, 0xFF, 0xFF) : RGB(0x12, 0x16, 0x22));
        theme::DrawLabel(dc, g_inputHint, RECT{S(12), S(4), rc.right - S(12), S(26)},
                         g_notch.calmMeta, g_notch.cSecondary);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_CTLCOLOREDIT: {
        HDC dc = reinterpret_cast<HDC>(wParam);
        SetBkColor(dc, g_notch.settings.light ? RGB(0xFF, 0xFF, 0xFF) : RGB(0x12, 0x16, 0x22));
        SetTextColor(dc, g_notch.cText);
        static HBRUSH brush = nullptr;
        if (!brush) brush = CreateSolidBrush(g_notch.settings.light ? RGB(0xFF, 0xFF, 0xFF) : RGB(0x12, 0x16, 0x22));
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


// --- Camera (Media Foundation source reader on a worker thread) ------------
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>

std::atomic<bool> g_camRun{false};
std::mutex g_camMutex;
Gdiplus::Bitmap* g_camSharedFrame = nullptr;
std::wstring g_camSharedError;

void CameraThreadMain() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    HRESULT hr = MFStartup(MF_VERSION);
    if (FAILED(hr)) {
        std::lock_guard<std::mutex> lock(g_camMutex);
        g_camSharedError = L"Media Foundation unavailable";
        PostNotchData(6);
        return;
    }
    ComPtr<IMFAttributes> attributes;
    std::wstring error;
    if (FAILED(MFCreateAttributes(attributes.out(), 1)) ||
        FAILED(attributes->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                                   MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID))) {
        error = L"No camera found";
    }
    IMFActivate** devices = nullptr;
    UINT32 count = 0;
    ComPtr<IMFMediaSource> source;
    if (error.empty() && FAILED(MFEnumDeviceSources(attributes.p, &devices, &count))) {
        error = L"No camera found";
    }
    if (error.empty() && count == 0) error = L"No camera found";
    if (error.empty()) {
        if (FAILED(devices[0]->ActivateObject(__uuidof(IMFMediaSource),
                                              reinterpret_cast<void**>(source.out())))) {
            error = L"Camera busy";
        }
    }
    if (devices) {
        for (UINT32 i = 0; i < count; ++i) devices[i]->Release();
        CoTaskMemFree(devices);
    }
    ComPtr<IMFSourceReader> reader;
    Gdiplus::Bitmap* latest = nullptr;
    UINT32 width = 640, height = 480;
    if (error.empty() && FAILED(MFCreateSourceReaderFromMediaSource(source.p, nullptr, reader.out()))) {
        error = L"Camera init failed";
    }
    if (error.empty()) {
        ComPtr<IMFMediaType> type;
        if (SUCCEEDED(MFCreateMediaType(type.out()))) {
            type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
            // Partial type (no frame size): the source reader inserts a
            // converter and negotiates the actual capture size.
            if (SUCCEEDED(reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
                                                      nullptr, type.p))) {
                ComPtr<IMFMediaType> current;
                if (SUCCEEDED(reader->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
                                                          current.out()))) {
                    UINT64 sz = 0;
                    if (SUCCEEDED(current->GetUINT64(MF_MT_FRAME_SIZE, &sz))) {
                        width = static_cast<UINT32>(sz >> 32);
                        height = static_cast<UINT32>(sz & 0xFFFFFFFFULL);
                    }
                }
            }
        }
    }
    while (g_camRun.load() && error.empty()) {
        ComPtr<IMFSample> sample;
        DWORD flags = 0;
        hr = reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, nullptr,
                                &flags, nullptr, sample.out());
        if (FAILED(hr)) {
            error = L"Camera read failed";
            break;
        }
        if (!sample) continue;
        ComPtr<IMFMediaBuffer> buffer;
        if (FAILED(sample->ConvertToContiguousBuffer(buffer.out()))) continue;
        BYTE* data = nullptr;
        DWORD maxLen = 0, len = 0;
        if (FAILED(buffer->Lock(&data, &maxLen, &len))) continue;
        if (width > 0 && height > 0 && len >= width * height * 4) {
            auto* bmp = new Gdiplus::Bitmap(static_cast<INT>(width), static_cast<INT>(height),
                                            static_cast<INT>(width * 4), PixelFormat32bppRGB, data);
            if (bmp->GetLastStatus() == Gdiplus::Ok) {
                if (latest) delete latest;
                latest = bmp;
            } else {
                delete bmp;
            }
        }
        buffer->Unlock();
        if (latest) {
            std::lock_guard<std::mutex> lock(g_camMutex);
            if (g_camSharedFrame) delete g_camSharedFrame;
            g_camSharedFrame = latest->Clone(0, 0, latest->GetWidth(), latest->GetHeight(),
                                             PixelFormat32bppARGB);
            g_camSharedError.clear();
            latest = nullptr;
            PostNotchData(6);
        }
    }
    if (latest) delete latest;
    if (!error.empty()) {
        std::lock_guard<std::mutex> lock(g_camMutex);
        g_camSharedError = error;
    }
    reader.reset();
    source.reset();
    MFShutdown();
    CoUninitialize();
}

void StartCamera() {
    if (g_notch.camRunning) return;
    g_notch.camRunning = true;
    g_camRun.store(true);
    g_notch.camError.clear();
    {
        std::lock_guard<std::mutex> lock(g_camMutex);
        g_camSharedError.clear();
    }
    std::thread(CameraThreadMain).detach();
}

void StopCamera() {
    g_notch.camRunning = false;
    g_camRun.store(false);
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

std::int64_t SystemTimeToTicks(const SYSTEMTIME& st) {
    FILETIME ft{};
    SystemTimeToFileTime(&st, &ft);
    ULARGE_INTEGER v{};
    v.LowPart = ft.dwLowDateTime;
    v.HighPart = ft.dwHighDateTime;
    return static_cast<std::int64_t>(v.QuadPart);
}

int NextEventIndex() {
    SYSTEMTIME now{};
    GetLocalTime(&now);
    std::int64_t nowTicks = SystemTimeToTicks(now);
    int best = -1;
    std::int64_t bestTicks = LLONG_MAX;
    for (int i = 0; i < static_cast<int>(g_notch.events.size()); ++i) {
        std::int64_t t = SystemTimeToTicks(g_notch.events[static_cast<size_t>(i)].when);
        if (t >= nowTicks && t < bestTicks) {
            bestTicks = t;
            best = i;
        }
    }
    return best;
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
    int kind = 9; // 0 agent, 1 timer done, 2 alarm, 3 music playing, 4 timer,
                  // 5 focus, 6 stopwatch, 7 music paused, 8 event, 9 idle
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
    // 0: an agent needs a decision
    for (auto& a : g_notch.agents) {
        if (a.status.find(L"wait") != std::wstring::npos ||
            a.status.find(L"permission") != std::wstring::npos ||
            a.status.find(L"need") != std::wstring::npos) {
            info.kind = 0;
            info.dot = true;
            info.dotColor = RGB(0xF0, 0xA0, 0x3C);
            info.text = a.agent + L" · " + ScreenName(SCR_AGENTS);
            return info;
        }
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
    bool musicShown = g_notch.settings.wMusic && g_notch.music.hasSession &&
                      !g_notch.music.title.empty();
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
    if (g_notch.settings.wEvent) {
        int ei = NextEventIndex();
        if (ei >= 0) {
            SYSTEMTIME now{};
            GetLocalTime(&now);
            std::int64_t diffTicks = SystemTimeToTicks(g_notch.events[static_cast<size_t>(ei)].when) -
                                     SystemTimeToTicks(now);
            std::int64_t mins = diffTicks / 600000000LL;
            if (mins <= 120) {
                info.kind = 8;
                info.dot = true;
                info.dotColor = RGB(0x4C, 0xC3, 0x8A);
                if (mins <= 0) info.text = g_notch.events[static_cast<size_t>(ei)].title;
                else if (mins < 60) info.text = g_notch.events[static_cast<size_t>(ei)].title +
                                                L" in " + std::to_wstring(mins) + L"m";
                else info.text = g_notch.events[static_cast<size_t>(ei)].title + L" in " +
                                 std::to_wstring(mins / 60) + L"h";
                return info;
            }
        }
    }
    info.kind = 9;
    info.dot = true;
    info.dotColor = theme::kAccent;
    std::wstring parts;
    if (g_notch.settings.wClock) parts += ClockText();
    if (g_notch.settings.wWeather && g_weatherOkOut) {
        wchar_t buf[32]{};
        swprintf_s(buf, L"%.0f°C", g_weatherTempOut);
        if (!parts.empty()) parts += L" · ";
        parts += buf;
    }
    info.text = parts.empty() ? L"KeyShorts" : parts;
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
    case SCR_MUSIC: return 196;
    case SCR_TIMER: return 336;
    case SCR_CLIP: return 384;
    case SCR_FILES: return 336;
    case SCR_PLAN: return 356;
    case SCR_WEATHER: return 262;
    case SCR_VOLUME: return 320;
    case SCR_AGENTS: return 336;
    case SCR_TRANSLATE: return 296;
    case SCR_CAMERA: return 356;
    case SCR_SHORTCUTS: return 320;
    case SCR_SETTINGS: return 372;
    default: return kPanelH;
    }
}

double ExpandedWidth() {
    // Song home is narrower (video music-panel proportions); all-menus
    // grid and every other screen use the full panel width.
    if (g_notch.screen == SCR_HOME && g_notch.homeView == 0) return static_cast<double>(S(460));
    return static_cast<double>(S(kPanelW));
}

SizeWH ExpandedSize() {
    int h = ScreenHeightLogical(g_notch.screen);
    if (g_notch.screen == SCR_HOME && g_notch.homeView == 1) h = 372; // all-menus grid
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
    if (g_notch.settings.perf == 3) { // Still: no motion at all
        g_notch.curW = target.w;
        g_notch.curH = target.h;
        g_notch.velW = g_notch.velH = 0;
        g_notch.animating = false;
        g_notch.animLastQpc = 0;
        return;
    }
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
    HDC measureDC = GetDC(g_notch.hwnd);
    HGDIOBJ old = SelectObject(measureDC, font);
    int avail = rect.right - rect.left - S(8);
    std::vector<std::wstring> lines;
    std::wstring cur;
    size_t start = 0;
    auto flushWord = [&](std::wstring word) {
        std::wstring trial = cur.empty() ? word : cur + L" " + word;
        SIZE sz{};
        GetTextExtentPoint32W(measureDC, trial.c_str(), static_cast<int>(trial.size()), &sz);
        if (sz.cx > avail && !cur.empty()) {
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
    std::vector<int> lineWidths;
    if (centered) {
        for (auto& line : lines) {
            SIZE sz{};
            GetTextExtentPoint32W(measureDC, line.c_str(), static_cast<int>(line.size()), &sz);
            lineWidths.push_back(static_cast<int>(sz.cx));
        }
    }
    SelectObject(measureDC, old);
    ReleaseDC(g_notch.hwnd, measureDC);
    int y = rect.top;
    if (centered) {
        int totalH = static_cast<int>(lines.size()) * lineHeight;
        int availH = rect.bottom - rect.top;
        if (totalH < availH) y = rect.top + (availH - totalH) / 2;
    }
    int li = 0;
    for (auto& line : lines) {
        if (y + lineHeight > rect.bottom) break;
        bool manual = centered && li < static_cast<int>(lineWidths.size()) &&
                      lineWidths[static_cast<size_t>(li)] <= rect.right - rect.left;
        if (manual) {
            int lw = lineWidths[static_cast<size_t>(li)];
            int lx = rect.left + ((rect.right - rect.left) - lw) / 2;
            DrawNotchLabel(dc, line, RECT{lx, y, lx + lw + S(16), y + lineHeight}, font, color, 0);
        } else {
            DrawNotchLabel(dc, line, RECT{rect.left, y, rect.right, y + lineHeight}, font, color,
                           centered ? 1 : 0);
        }
        ++li;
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

const wchar_t* ScreenMonogram(int screen) {
    switch (screen) {
    case SCR_HOME: return L"H";
    case SCR_MUSIC: return L"\xE8D6";
    case SCR_TIMER: return L"T";
    case SCR_CLIP: return L"C";
    case SCR_FILES: return L"F";
    case SCR_PLAN: return L"P";
    case SCR_WEATHER: return L"W";
    case SCR_VOLUME: return L"V";
    case SCR_AGENTS: return L"A";
    case SCR_TRANSLATE: return L"Tr";
    case SCR_CAMERA: return L"Ca";
    case SCR_SHORTCUTS: return L"Sc";
    case SCR_SETTINGS: return L"Se";
    default: return L"?";
    }
}

HFONT MonogramFont(int screen) {
    return screen == SCR_MUSIC ? theme::Font().icon : g_notch.calmMetaBold;
}

HFONT SerifFont() { return g_notch.serif ? g_notch.serif : g_notch.calmWord; }

HFONT SerifSmallFont() { return g_notch.serifSmall ? g_notch.serifSmall : g_notch.calmMetaBold; }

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

void SliderDraw(HDC dc, const RECT& track, double frac, COLORREF fill) {
    if (frac < 0.0) frac = 0.0;
    if (frac > 1.0) frac = 1.0;
    theme::FillRound(dc, track, (track.bottom - track.top) / 2, RGB(0x2C, 0x2C, 0x2C));
    RECT filled = track;
    filled.right = track.left + static_cast<int>((track.right - track.left) * frac);
    if (filled.right > filled.left) {
        theme::FillRound(dc, filled, (track.bottom - track.top) / 2, fill);
    }
    int kx = track.left + static_cast<int>((track.right - track.left) * frac);
    int kr = S(6);
    int ky = (track.top + track.bottom) / 2;
    theme::FillEllipse(dc, RECT{kx - kr, ky - kr, kx + kr, ky + kr}, RGB(0xFF, 0xFF, 0xFF));
}

bool BatteryInfo(int* percent, bool* charging) {
    SYSTEM_POWER_STATUS st{};
    if (!GetSystemPowerStatus(&st)) return false;
    if (st.BatteryLifePercent == 255) return false;
    *percent = st.BatteryLifePercent;
    *charging = st.ACLineStatus == 1;
    return true;
}

std::wstring LongDateText() {
    static const wchar_t* kDays[] = {L"Sunday", L"Monday", L"Tuesday", L"Wednesday",
                                     L"Thursday", L"Friday", L"Saturday"};
    static const wchar_t* kMonths[] = {L"January", L"February", L"March", L"April", L"May", L"June",
                                       L"July", L"August", L"September", L"October", L"November", L"December"};
    SYSTEMTIME st{};
    GetLocalTime(&st);
    int day = st.wDay;
    const wchar_t* suffix = L"th";
    int mod10 = day % 10, mod100 = day % 100;
    if (mod10 == 1 && mod100 != 11) suffix = L"st";
    else if (mod10 == 2 && mod100 != 12) suffix = L"nd";
    else if (mod10 == 3 && mod100 != 13) suffix = L"rd";
    wchar_t buf[96]{};
    swprintf_s(buf, L"%s, %d%s %s %d", kDays[st.wDayOfWeek % 7], day, suffix,
               kMonths[std::max(0, std::min(11, st.wMonth - 1))], st.wYear);
    return buf;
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
    if (screen == 99) { // menu: three rounded bars, shorter middle bar
        int bw = FS(16), bh = std::max(1, FS(2)), gapY = FS(3);
        int totalH = bh * 3 + gapY * 2;
        int y0 = cy - totalH / 2;
        for (int i = 0; i < 3; ++i) {
            int w = (i == 1) ? FS(11) : bw;
            int x = cx - w / 2;
            int yy = y0 + i * (bh + gapY);
            theme::FillRound(dc, RECT{x, yy, x + w, yy + bh}, std::max(1, FS(1)), ink);
        }
        return;
    }
    if (screen == SCR_PLAN) {
        for (int i = 0; i < 3; ++i) {
            int yy = cy - SS(6) + i * SS(6);
            int dr = std::max(1, SS(2));
            theme::FillEllipse(dc, RECT{cx - SS(9), yy - dr, cx - SS(9) + dr * 2, yy + dr}, ink);
            theme::FillRound(dc, RECT{cx - SS(4), yy - SS(2), cx + SS(9), yy + SS(2)}, SS(2), ink);
        }
        return;
    }
    DrawNotchLabel(dc, L"\xE8D6", r, theme::Font().icon, ink, 1);
}


void DrawGearIcon(HDC dc, const RECT& r, COLORREF color, COLORREF /*holeColor*/) {
    int cx = (r.left + r.right) / 2;
    int cy = (r.top + r.bottom) / 2;
    Gdiplus::Graphics g(dc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    // Clean cog: shallow teeth on a round rim, sampled along the arcs and
    // sized to the button rect. The old straight-chord star (root 5 / tip 7
    // with chord-connected rim points) read as a spiky asterisk at 24px.
    double fit = std::min(r.right - r.left, r.bottom - r.top);
    double tipR = fit * 0.34;
    double rootR = tipR * 0.78;
    auto gp = [&](double ang, double rad) {
        return Gdiplus::PointF(
            static_cast<Gdiplus::REAL>(cx + std::cos(ang) * rad),
            static_cast<Gdiplus::REAL>(cy + std::sin(ang) * rad));
    };
    const double kHalfRoot = 0.32, kHalfTip = 0.17;
    std::vector<Gdiplus::PointF> pts;
    for (int i = 0; i < 8; ++i) {
        double a = -3.14159265 / 2.0 + i * 3.14159265 / 4.0;
        double rootL = a - kHalfRoot, tipL = a - kHalfTip;
        double tipRr = a + kHalfTip, rootRr = a + kHalfRoot;
        if (i > 0) {
            double prevRootR = a - 3.14159265 / 4.0 + kHalfRoot;
            for (int s = 1; s <= 3; ++s) {
                pts.push_back(gp(prevRootR + (rootL - prevRootR) * s / 4.0, rootR));
            }
        }
        pts.push_back(gp(rootL, rootR));
        pts.push_back(gp(tipL, tipR));
        for (int s = 1; s <= 2; ++s) {
            pts.push_back(gp(tipL + (tipRr - tipL) * s / 3.0, tipR));
        }
        pts.push_back(gp(tipRr, tipR));
        pts.push_back(gp(rootRr, rootR));
    }
    { // closing root arc back to the first tooth
        double start = -3.14159265 / 2.0 + 7 * 3.14159265 / 4.0 + kHalfRoot;
        double end = -3.14159265 / 2.0 - kHalfRoot + 2 * 3.14159265;
        for (int s = 1; s <= 3; ++s) {
            pts.push_back(gp(start + (end - start) * s / 4.0, rootR));
        }
    }
    Gdiplus::GraphicsPath gear;
    gear.AddPolygon(pts.data(), static_cast<INT>(pts.size()));
    double holeR = tipR * 0.30;
    gear.AddEllipse(static_cast<Gdiplus::REAL>(cx - holeR),
                    static_cast<Gdiplus::REAL>(cy - holeR),
                    static_cast<Gdiplus::REAL>(holeR * 2),
                    static_cast<Gdiplus::REAL>(holeR * 2));
    Gdiplus::SolidBrush brush(ToGdiColor(color));
    g.FillPath(&brush, &gear);
}

void DrawChrome(HDC dc, int width) {
    if (!g_notch.expanded) return;
    int pad = S(18);
    // Top-left nav cluster.
    struct ClusterBtn { int screen; int kind; int param; };
    static const ClusterBtn kCluster[4] = {
        {SCR_HOME, A_NavHome, 0},
        {SCR_CLIP, A_Tab, SCR_CLIP},
        {SCR_TIMER, A_Tab, SCR_TIMER},
        {99, A_NavMenu, 0},
    };
    int btnW = S(22), btnH = S(22), gap = S(5);
    int clusterW = btnW * 4 + gap * 3 + S(4);
    RECT cluster{pad, S(3), pad + clusterW, S(3) + btnH + S(4)};
    // Frosted pill: no border/highlight — PresentFrame blends this fill
    // toward translucent white and DWM blurs the backdrop behind it.
    theme::FillRound(dc, cluster, (cluster.bottom - cluster.top) / 2, RGB(0x2E, 0x2E, 0x33));
    for (int i = 0; i < 4; ++i) {
        int bx = cluster.left + S(2) + i * (btnW + gap);
        RECT btn{bx, cluster.top + S(2), bx + btnW, cluster.bottom - S(2)};
        if (kCluster[i].screen >= 0 && kCluster[i].screen < kScreenCount) {
            g_notch.tabRects[kCluster[i].screen] = btn;
        }
        bool active = false;
        if (i == 0) active = g_notch.screen == SCR_HOME && g_notch.homeView == 0;
        else if (i == 3) active = g_notch.screen == SCR_HOME && g_notch.homeView == 1;
        else active = g_notch.screen == kCluster[i].param;
        bool hot = ActionHot(kCluster[i].kind, kCluster[i].param);
        if (hot && !active) {
            theme::FillRound(dc, btn, S(9), RGB(0x26, 0x26, 0x26));
        }
        DrawNavIcon(dc, btn, kCluster[i].screen, active);
        RegAction(btn, kCluster[i].kind, kCluster[i].param);
    }
    // Top-right: battery + gear (Settings).
    int gearSize = S(24);
    RECT gear{width - pad - gearSize, S(4), width - pad, S(4) + gearSize};
    g_notch.tabRects[SCR_SETTINGS] = gear;
    {
        bool hot = ActionHot(A_GearMenu, SCR_SETTINGS);
        if (hot || g_notch.screen == SCR_SETTINGS || g_notch.menuOpen) {
            theme::FillEllipse(dc, gear, hot ? RGB(0x22, 0x22, 0x22) : RGB(0x1A, 0x1A, 0x1A));
        }
        DrawGearIcon(dc, gear,
                     g_notch.screen == SCR_SETTINGS ? g_notch.cText : RGB(0x99, 0x99, 0x99),
                     RGB(0, 0, 0));
        RegAction(gear, A_GearMenu, SCR_SETTINGS);
        bool notify = g_notch.ringingAlarm >= 0 || AnyTimerDone();
        for (auto& a : g_notch.agents) {
            if (a.status.find(L"wait") != std::wstring::npos) notify = true;
        }
        if (notify) {
            int nr = S(4);
            theme::FillEllipse(dc, RECT{gear.right - nr * 2 - S(2), gear.top + S(1),
                                        gear.right - S(2), gear.top + S(1) + nr * 2},
                               RGB(0xF0, 0x4C, 0x4C));
        }
    }
    int pct = 0;
    bool charging = false;
    if (BatteryInfo(&pct, &charging)) {
        wchar_t buf[16]{};
        swprintf_s(buf, L"%d%%", pct);
        // Clean battery: taller thin-outline body (the old 8px body with a
        // thick stroke and overlapping nub read as a chunky blob), a small
        // solid nub, and the level as an inset fill. % text sits
        // right-aligned just before the body.
        int cyGear = (gear.top + gear.bottom) / 2;
        int batW = S(21), batH = S(11), nubW = S(2), nubGap = S(1);
        int batRight = gear.left - S(9) - nubGap - nubW;
        RECT bat{batRight - batW, cyGear - batH / 2, batRight, cyGear - batH / 2 + batH};
        int txtRight = bat.left - S(8);
        RECT txt{txtRight - S(52), gear.top, txtRight, gear.bottom};
        DrawNotchLabel(dc, buf, txt, g_notch.calmMeta, RGB(0xB5, 0xB5, 0xB5), 2);
        COLORREF batOutline = RGB(0x99, 0x99, 0x99); // matches the gear's inactive gray
        theme::StrokeRound(dc, bat, S(3), batOutline, 1.4f);
        theme::FillRound(dc, RECT{bat.right + nubGap, cyGear - S(2), bat.right + nubGap + nubW, cyGear + S(2)},
                         S(1), batOutline);
        if (pct > 0) {
            int inset = S(2);
            int innerW = (bat.right - bat.left) - inset * 2;
            int fillW = std::min(innerW, std::max(S(2), innerW * pct / 100));
            COLORREF fillCol = charging ? kGreen
                                        : (pct <= 20 ? RGB(0xF0, 0x4C, 0x4C) : RGB(0xED, 0xED, 0xEF));
            theme::FillRound(dc, RECT{bat.left + inset, bat.top + inset,
                                      bat.left + inset + fillW, bat.bottom - inset},
                             S(2), fillCol);
        }
    }
    // Gear dropdown menu (Customise Home / Open Settings / Hide / Quit).
    if (g_notch.menuOpen) {
        int mw = S(208);
        int mh = S(38) * 3 + S(12);
        RECT menu{width - pad - mw, gear.bottom + S(8), width - pad, gear.bottom + S(8) + mh};
        theme::FillRound(dc, menu, S(12), RGB(0x1C, 0x1C, 0x1E));
        theme::StrokeRound(dc, menu, S(12), g_notch.cHairline);
        struct MenuItem { const wchar_t* label; bool danger; };
        static const MenuItem kItems[3] = {{L"Open Settings", false},
                                           {L"Hide island", false},
                                           {L"Quit KeyShorts", true}};
        int iy = menu.top + S(6);
        for (int i = 0; i < 3; ++i) {
            RECT item{menu.left + S(6), iy, menu.right - S(6), iy + S(38)};
            bool hot = ActionHot(A_MenuItem, i);
            if (hot) theme::FillRound(dc, item, S(8), RGB(0x2A, 0x2A, 0x2E));
            DrawNotchLabel(dc, kItems[i].label, RECT{item.left + S(12), item.top, item.right - S(12), item.bottom},
                           g_notch.calmBody,
                           kItems[i].danger ? RGB(0xF0, 0x4C, 0x4C) : g_notch.cText, 0);
            RegAction(item, A_MenuItem, i);
            if (i < 2) theme::FillSolid(dc, RECT{item.left + S(12), item.bottom, item.right - S(12), item.bottom + 1}, g_notch.cHairline);
            iy += S(38);
        }
    }
}

void DrawHeadphones(HDC dc, const RECT& r, COLORREF color) {
    Gdiplus::Graphics g(dc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    Gdiplus::Pen pen(ToGdiColor(color), static_cast<Gdiplus::REAL>(std::max(1.0f, S(2) * 0.7f)));
    int padX = S(3);
    g.DrawArc(&pen, Gdiplus::RectF(static_cast<Gdiplus::REAL>(r.left + padX),
                                   static_cast<Gdiplus::REAL>(r.top + S(2)),
                                   static_cast<Gdiplus::REAL>((r.right - r.left) - padX * 2),
                                   static_cast<Gdiplus::REAL>((r.bottom - r.top) - S(6))),
              180.0f, 180.0f);
    int earW = S(5), earH = S(10);
    theme::FillRound(dc, RECT{r.left + padX - S(1), r.top + (r.bottom - r.top) / 2 - S(2),
                              r.left + padX - S(1) + earW, r.top + (r.bottom - r.top) / 2 - S(2) + earH},
                     S(2), color);
    theme::FillRound(dc, RECT{r.right - padX - earW + S(1), r.top + (r.bottom - r.top) / 2 - S(2),
                              r.right - padX - earW + S(1) + earW, r.top + (r.bottom - r.top) / 2 - S(2) + earH},
                     S(2), color);
}

void PaintHome(HDC dc, int width, int height) {
    int pad = S(18);
    int bottom = height - S(12);
    if (g_notch.homeView == 1) {
        // All-menus launcher (last cluster tab).
        DrawNotchLabel(dc, TrWord(17), RECT{pad, S(46), pad + S(300), S(76)}, SerifFont(), g_notch.cText, 0);
        DrawNotchLabel(dc, L"Every menu, one place", RECT{pad + S(150), S(54), width - pad, S(72)},
                       g_notch.calmMeta, g_notch.cMuted, 0);
        struct TileDef { int screen; const wchar_t* sub; COLORREF top; COLORREF bot; };
        static const TileDef kTiles[12] = {
            {SCR_MUSIC, L"Controls & progress", RGB(0xC2, 0x3B, 0x2E), RGB(0xE8, 0x73, 0x4A)},
            {SCR_TIMER, L"Timers & focus", RGB(0x6D, 0x3B, 0xD8), RGB(0x9B, 0x5C, 0xFF)},
            {SCR_CLIP, L"Copied, kept", RGB(0x1E, 0x6F, 0xE8), RGB(0x3B, 0x8C, 0xFF)},
            {SCR_FILES, L"Parked files", RGB(0x0E, 0x9B, 0x8A), RGB(0x2E, 0xC4, 0xB6)},
            {SCR_PLAN, L"Tasks & notes", RGB(0x2B, 0x4A, 0xC8), RGB(0x4A, 0x6B, 0xE8)},
            {SCR_WEATHER, L"Sky, at a glance", RGB(0x2F, 0x7B, 0xF2), RGB(0x7E, 0xC8, 0xFF)},
            {SCR_VOLUME, L"Per-app volume", RGB(0x1F, 0xA8, 0x4A), RGB(0x4C, 0xD9, 0x6B)},
            {SCR_AGENTS, L"Connect locally", RGB(0xD8, 0x8A, 0x17), RGB(0xF5, 0xB0, 0x42)},
            {SCR_TRANSLATE, L"11 languages", RGB(0xD8, 0x3E, 0x8C), RGB(0xF0, 0x62, 0xA8)},
            {SCR_CAMERA, L"Photo and video", RGB(0x7B, 0x4A, 0xD8), RGB(0xA8, 0x6B, 0xF0)},
            {SCR_SHORTCUTS, L"Keys & gestures", RGB(0x4A, 0x55, 0x68), RGB(0x71, 0x80, 0x96)},
            {SCR_SETTINGS, L"Make it yours", RGB(0x3A, 0x3A, 0x40), RGB(0x5A, 0x5A, 0x62)},
        };
        int gap = S(8);
        int cols = 3;
        int tileW = (width - pad * 2 - gap * (cols - 1)) / cols;
        int top = S(84);
        int availH = bottom - top;
        int tileH = (availH - gap * 3) / 4;
        for (int i = 0; i < 12; ++i) {
            int col = i % cols, row = i / cols;
            RECT tile{pad + col * (tileW + gap), top + row * (tileH + gap),
                      pad + col * (tileW + gap) + tileW, top + row * (tileH + gap) + tileH};
            int scenicH = tileH - S(27);
            {
                RoundedClipGuard guard(dc, tile, S(12));
                Gdiplus::Graphics& g = guard.g;
                Gdiplus::LinearGradientBrush brush(
                    Gdiplus::PointF(0.0f, static_cast<Gdiplus::REAL>(tile.top)),
                    Gdiplus::PointF(0.0f, static_cast<Gdiplus::REAL>(tile.top + scenicH)),
                    ToGdiColor(kTiles[i].top), ToGdiColor(kTiles[i].bot));
                g.FillRectangle(&brush, Gdiplus::Rect(tile.left, tile.top, tile.right - tile.left, scenicH));
                Gdiplus::SolidBrush foot(ToGdiColor(RGB(0x14, 0x14, 0x14)));
                g.FillRectangle(&foot, Gdiplus::Rect(tile.left, tile.top + scenicH, tile.right - tile.left, tileH));
            }
            DrawNotchLabel(dc, ScreenMonogram(kTiles[i].screen),
                           RECT{tile.left, tile.top + S(2), tile.right, tile.top + scenicH - S(4)},
                           MonogramFont(kTiles[i].screen), RGB(255, 255, 255), 1);
            DrawNotchLabel(dc, ScreenName(kTiles[i].screen),
                           RECT{tile.left + S(4), tile.top + scenicH + S(1), tile.right - S(4),
                                tile.top + scenicH + S(15)},
                           SerifSmallFont(), RGB(255, 255, 255), 1);
            DrawNotchLabel(dc, kTiles[i].sub,
                           RECT{tile.left + S(4), tile.top + scenicH + S(15), tile.right - S(4), tile.bottom - S(1)},
                           g_notch.calmMeta, g_notch.cMuted, 1);
            RegAction(tile, A_Tab, kTiles[i].screen);
        }
        return;
    }

    // Song home: the video's music panel, full width.
    bool shown = g_notch.music.hasSession && !g_notch.music.title.empty();
    COLORREF tintMid = g_notch.music.hasTint && !g_notch.settings.light ? g_notch.music.tintMid : theme::kAccent;
    RECT art{pad, S(46), pad + S(48), S(46) + S(48)};
    DrawArt(dc, art);
    int textX = art.right + S(14);
    int titleRight = width - pad;
    if (shown && g_notch.music.playing && g_notch.settings.perf < 3) {
        titleRight = width - pad - EqWidth() - S(12);
        DrawEqBars(dc, width - pad - EqWidth(), S(62), true);
    }
    DrawNotchLabel(dc, shown ? g_notch.music.title : L"No music playing",
                   RECT{textX, S(48), titleRight, S(72)}, SerifFont(),
                   shown ? g_notch.cText : g_notch.cSecondary, 0);
    std::wstring artist = shown ? g_notch.music.artist : L"Play a song in Spotify or your browser";
    if (shown && !g_notch.music.app.empty() && !artist.empty()) artist += L" · " + g_notch.music.app;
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

    // Grouped transport cluster: list · prev · play · next · headphones.
    int playSize = S(38), sideSize = S(30), iconSize = S(26);
    int gapA = S(12), gapB = S(20);
    int totalW = iconSize + gapA + sideSize + gapB + playSize + gapB + sideSize + gapA + iconSize;
    int gx = (width - totalW) / 2;
    int cyBase = S(132);
    RECT listR{gx, cyBase + S(6), gx + iconSize, cyBase + S(6) + iconSize};
    RECT prevR{listR.right + gapA, cyBase + S(4), listR.right + gapA + sideSize, cyBase + S(4) + sideSize};
    RECT playR{prevR.right + gapB, cyBase, prevR.right + gapB + playSize, cyBase + playSize};
    RECT nextR{playR.right + gapB, cyBase + S(4), playR.right + gapB + sideSize, cyBase + S(4) + sideSize};
    RECT hpR{nextR.right + gapA, cyBase + S(6), nextR.right + gapA + iconSize, cyBase + S(6) + iconSize};
    g_notch.prevRect = prevR;
    g_notch.playRect = playR;
    g_notch.nextRect = nextR;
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
    DrawHeadphones(dc, hpR, g_notch.cSecondary);
    RegAction(hpR, A_Tab, SCR_VOLUME);
}


void PaintMusic(HDC dc, int width, int height) {
    (void)height;
    int pad = S(18);
    COLORREF tintMid = g_notch.music.hasTint && !g_notch.settings.light ? g_notch.music.tintMid : theme::kAccent;
    COLORREF tintBright = g_notch.music.hasTint && !g_notch.settings.light ? g_notch.music.tintBright : theme::kAccentHover;
    bool musicShown = g_notch.music.hasSession && !g_notch.music.title.empty();

    RECT art{pad, S(46), pad + S(48), S(46) + S(48)};
    DrawArt(dc, art);
    int textX = art.right + S(14);
    int titleRight = width - pad;
    if (musicShown && g_notch.music.playing && g_notch.settings.perf < 3) {
        titleRight = width - pad - EqWidth() - S(12);
        DrawEqBars(dc, width - pad - EqWidth(), S(62), true);
    }
    DrawNotchLabel(dc, musicShown ? g_notch.music.title : L"No music playing",
                   RECT{textX, S(48), titleRight, S(72)}, SerifFont(),
                   musicShown ? g_notch.cText : g_notch.cSecondary, 0);
    std::wstring artist = musicShown ? g_notch.music.artist : L"Nothing is playing right now";
    if (musicShown && !g_notch.music.app.empty() && !artist.empty()) artist += L" · " + g_notch.music.app;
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
            Gdiplus::Graphics g(dc);
            g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
            Gdiplus::GraphicsPath fillPath;
            AddRoundPath(fillPath, filled, S(2));
            Gdiplus::LinearGradientBrush brush(
                Gdiplus::PointF(static_cast<Gdiplus::REAL>(filled.left), 0.0f),
                Gdiplus::PointF(static_cast<Gdiplus::REAL>(filled.right), 0.0f),
                ToGdiColor(tintBright), ToGdiColor(tintMid));
            g.FillPath(&brush, &fillPath);
        }
    }
    DrawNotchLabel(dc, FormatClock(drawPos), elapsedR, g_notch.calmMetaBold, tintBright, 0);
    DrawNotchLabel(dc, FormatClock(dur), durR, g_notch.calmMetaBold, tintBright, 2);

    // Grouped transport cluster: list · prev · play · next · headphones.
    int playSize = S(38), sideSize = S(30), iconSize = S(26);
    int gapA = S(12), gapB = S(20);
    int totalW = iconSize + gapA + sideSize + gapB + playSize + gapB + sideSize + gapA + iconSize;
    int gx = (width - totalW) / 2;
    int cyBase = S(132);
    RECT listR{gx, cyBase + S(6), gx + iconSize, cyBase + S(6) + iconSize};
    RECT prevR{listR.right + gapA, cyBase + S(4), listR.right + gapA + sideSize, cyBase + S(4) + sideSize};
    RECT playR{prevR.right + gapB, cyBase, prevR.right + gapB + playSize, cyBase + playSize};
    RECT nextR{playR.right + gapB, cyBase + S(4), playR.right + gapB + sideSize, cyBase + S(4) + sideSize};
    RECT hpR{nextR.right + gapA, cyBase + S(6), nextR.right + gapA + iconSize, cyBase + S(6) + iconSize};
    g_notch.prevRect = prevR;
    g_notch.playRect = playR;
    g_notch.nextRect = nextR;
    DrawNotchLabel(dc, L"\x2630", listR, g_notch.calmBody, g_notch.cSecondary, 1);
    RegAction(listR, A_OpenMain, 0);
    {
        int i1 = RegAction(prevR, A_Prev, 0);
        DrawTransportGlyph(dc, PressShrink(prevR, i1), 0, musicShown ? g_notch.cText : g_notch.cMuted);
        int i2 = RegAction(playR, A_Play, 0);
        DrawTransportGlyph(dc, PressShrink(playR, i2), g_notch.music.playing ? 2 : 1,
                           musicShown ? g_notch.cText : g_notch.cMuted);
        int i3 = RegAction(nextR, A_Next, 0);
        DrawTransportGlyph(dc, PressShrink(nextR, i3), 3, musicShown ? g_notch.cText : g_notch.cMuted);
    }
    DrawHeadphones(dc, hpR, g_notch.cSecondary);
    RegAction(hpR, A_Tab, SCR_VOLUME);
}


void PaintTimer(HDC dc, int width, int height) {
    int pad = S(18);
    int bottom = height - S(12);
    COLORREF tintMid = g_notch.music.hasTint && !g_notch.settings.light ? g_notch.music.tintMid : kBlue;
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
    int pad = S(18);
    int bottom = height - S(14);
    // Header row 1: leading clipboard tile + title + count chip, then a
    // wide left-aligned search pill stretching to the right edge.
    {
        RECT tile0{pad, S(48), pad + S(30), S(48) + S(30)};
        theme::FillRound(dc, tile0, S(8), g_notch.cRaisedHover);
        int gw = S(17), gh = S(22);
        int gx = (tile0.left + tile0.right) / 2 - gw / 2;
        int gy = (tile0.top + tile0.bottom) / 2 - gh / 2;
        theme::StrokeRound(dc, RECT{gx, gy, gx + gw, gy + gh}, S(3), g_notch.cSecondary, 1.6f);
        int clipW = S(9);
        int clipX = (tile0.left + tile0.right) / 2 - clipW / 2;
        theme::FillRound(dc, RECT{clipX, gy - S(2), clipX + clipW, gy + S(5)}, S(2), g_notch.cSecondary);
        Gdiplus::Graphics gg(dc);
        gg.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        Gdiplus::Pen gp(ToGdiColor(g_notch.cSecondary), 1.6f);
        gg.DrawLine(&gp, Gdiplus::Point(gx + S(3), gy + S(8)), Gdiplus::Point(gx + gw - S(3), gy + S(8)));
        gg.DrawLine(&gp, Gdiplus::Point(gx + S(3), gy + S(12)), Gdiplus::Point(gx + gw - S(6), gy + S(12)));
    }
    DrawNotchLabel(dc, L"Clipboard", RECT{pad + S(38), S(46), pad + S(150), S(78)}, SerifFont(), g_notch.cText, 0);
    if (!g_notch.clips.empty()) {
        SIZE tsz = theme::MeasureText(dc, L"Clipboard", SerifFont());
        int cntX = pad + S(38) + S(tsz.cx) + S(8);
        DrawNotchLabel(dc, std::to_wstring(g_notch.clips.size()) + L" items",
                       RECT{cntX, S(58), cntX + S(70), S(76)},
                       g_notch.calmMeta, g_notch.cMuted, 0);
    }
    RECT search{width - pad - S(240), S(48), width - pad, S(48) + S(28)};
    bool editingSearch = g_notch.clipEditSearch;
    theme::FillRound(dc, search, S(14),
                       (editingSearch || ActionHot(A_ClipSearch, 0)) ? g_notch.cRaisedHover
                                                                     : g_notch.cRaised);
    theme::StrokeRound(dc, search, S(14), g_notch.cHairline, 1.0f);
    if (editingSearch) theme::StrokeRound(dc, search, S(14), kBlue, 1.2f);
    DrawNotchLabel(dc, L"\x2315", RECT{search.left + S(6), search.top, search.left + S(24), search.bottom},
                   g_notch.calmBody, g_notch.cSecondary, 1);
    bool hasQuery = !g_notch.clipSearch.empty();
    if (editingSearch) {
        // Inline editing: draft text + blinking caret, clipped to the pill.
        int savedDC2 = SaveDC(dc);
        HRGN pillClip = CreateRoundRectRgn(search.left, search.top, search.right + 1,
                                           search.bottom + 1, S(26), S(26));
        SelectClipRgn(dc, pillClip);
        RECT textRect{search.left + S(26), search.top, search.right - S(8), search.bottom};
        HDC mdc = GetDC(g_notch.hwnd);
        HGDIOBJ mold = SelectObject(mdc, g_notch.calmBody);
        auto textW = [&](const std::wstring& s) {
            SIZE sz{};
            GetTextExtentPoint32W(mdc, s.c_str(), static_cast<int>(s.size()), &sz);
            return static_cast<int>(sz.cx);
        };
        int caretW = textW(g_notch.clipEditText.substr(0, static_cast<size_t>(g_notch.clipEditCaret)));
        int availW = textRect.right - textRect.left;
        int off = caretW > availW - S(4) ? caretW - (availW - S(4)) : 0;
        std::wstring disp = g_notch.clipEditText.empty() ? L"Search" : g_notch.clipEditText;
        DrawNotchLabel(dc, disp,
                       RECT{textRect.left - off, textRect.top, textRect.right - off, textRect.bottom},
                       g_notch.calmBody,
                       g_notch.clipEditText.empty() ? g_notch.cMuted : g_notch.cText, 0);
        SelectObject(mdc, mold);
        ReleaseDC(g_notch.hwnd, mdc);
        if ((GetTickCount64() / 530) % 2 == 0) {
            int cxp = textRect.left - off + caretW;
            theme::FillSolid(dc, RECT{cxp, search.top + S(5), cxp + 1, search.bottom - S(5)},
                             g_notch.cText);
        }
        RestoreDC(dc, savedDC2);
        DeleteObject(pillClip);
    } else {
        int textRight = hasQuery ? search.right - S(28) : search.right - S(10);
        DrawNotchLabel(dc, hasQuery ? g_notch.clipSearch : L"Search",
                       RECT{search.left + S(26), search.top, textRight, search.bottom},
                       g_notch.calmBody, hasQuery ? g_notch.cText : g_notch.cMuted, 0);
    }
    RegAction(search, A_ClipSearch, 0);
    if (hasQuery && !editingSearch) {
        RECT clearSearch{search.right - S(26), search.top + S(4), search.right - S(4), search.bottom - S(4)};
        bool ch = ActionHot(A_ClipSearchClear, 0);
        DrawNotchLabel(dc, L"\xD7", clearSearch, g_notch.calmBodyBold,
                       ch ? RGB(0xF0, 0x6A, 0x6A) : g_notch.cMuted, 1);
        RegAction(clearSearch, A_ClipSearchClear, 0);
    }

    // Filter segmented control: one raised track, the active segment is a
    // white pill with dark text (name + small count).
    struct FT { const wchar_t* name; int f; };
    static const FT kFilters[5] = {{L"All", 0}, {L"Pinned", 1}, {L"Text", 2}, {L"Images", 3}, {L"Files", 4}};
    // Equal-width segments with centered labels and no counts (the total
    // already sits in the title chip) for a clean segmented-control look.
    int segY = S(88), segH = S(26), segPad = S(9);
    int nameW = 0;
    for (int i = 0; i < 5; ++i) {
        // Measure every name bold; MeasureText reports at logical scale,
        // S() + slack converts to the physical size GDI+ draws at.
        SIZE nameSz = theme::MeasureText(dc, kFilters[i].name, g_notch.calmBodyBold);
        nameW = std::max(nameW, S(nameSz.cx) + S(5));
    }
    int segW = nameW + segPad * 2;
    int segTotal = segW * 5;
    theme::FillRound(dc, RECT{pad, segY, pad + segTotal, segY + segH}, segH / 2, g_notch.cRaisedHover);
    COLORREF segActiveBg = g_notch.settings.light ? RGB(0x17, 0x17, 0x1A) : RGB(0xF5, 0xF5, 0xF7);
    COLORREF segActiveFg = g_notch.settings.light ? RGB(0xF5, 0xF5, 0xF7) : RGB(0x14, 0x14, 0x16);
    COLORREF segHoverBg = g_notch.settings.light ? RGB(0xFF, 0xFF, 0xFF) : RGB(0x2A, 0x2A, 0x30);
    int fx = pad;
    for (int i = 0; i < 5; ++i) {
        bool on = g_notch.clipFilter == kFilters[i].f;
        RECT seg{fx, segY, fx + segW, segY + segH};
        RECT pill{seg.left + S(2), seg.top + S(2), seg.right - S(2), seg.bottom - S(2)};
        if (on) {
            theme::FillRound(dc, pill, (pill.bottom - pill.top) / 2, segActiveBg);
        } else if (ActionHot(A_ClipFilter, kFilters[i].f)) {
            theme::FillRound(dc, pill, (pill.bottom - pill.top) / 2, segHoverBg);
        }
        DrawNotchLabel(dc, kFilters[i].name, seg,
                       on ? g_notch.calmBodyBold : g_notch.calmBody,
                       on ? segActiveFg : g_notch.cSecondary, 1);
        RegAction(seg, A_ClipFilter, kFilters[i].f);
        fx += segW;
    }
    {
        // Ghost text actions at the filter row's right end (no pill fill;
        // a soft highlight appears only on hover).
        struct Row2Btn { const wchar_t* label; int kind; int param; bool danger; };
        static const Row2Btn row2Btns[3] = {
            {L"Files", A_Tab, SCR_FILES, false},
            {L"Add", A_ClipAddText, 0, false},
            {L"Clear", A_ClipClear, 0, true},
        };
        int bw[3], totalW = 0;
        for (int i = 0; i < 3; ++i) {
            SIZE bsz = theme::MeasureText(dc, row2Btns[i].label, g_notch.calmBody);
            bw[i] = S(bsz.cx) + S(20);
            totalW += bw[i] + S(4);
        }
        totalW -= S(4);
        int bx = width - pad - totalW;
        if (bx > pad + segTotal + S(12)) {
            for (int i = 0; i < 3; ++i) {
                RECT br{bx, segY, bx + bw[i], segY + segH};
                bool hot = ActionHot(row2Btns[i].kind, row2Btns[i].param);
                if (hot) theme::FillRound(dc, br, S(8), g_notch.cRaisedHover);
                COLORREF fg = row2Btns[i].danger
                                  ? (hot ? RGB(0xF0, 0x6A, 0x6A) : g_notch.cMuted)
                                  : (hot ? g_notch.cText : g_notch.cSecondary);
                DrawNotchLabel(dc, row2Btns[i].label, br, g_notch.calmBody, fg, 1);
                RegAction(br, row2Btns[i].kind, row2Btns[i].param);
                bx += bw[i] + S(4);
            }
        }
    }    int hairY = segY + segH + S(10);
    theme::FillSolid(dc, RECT{pad, hairY, width - pad, hairY + 1}, g_notch.cHairline);
    int contentY = hairY + S(10);

    // Filtered indices.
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
    if (idxs.empty()) {
        int zoneH = bottom - contentY;
        int midY = contentY + zoneH / 2;
        if (g_notch.clipFilter == 0 && g_notch.clipSearch.empty()) {
            DrawNotchLabel(dc, L"\x25A6", RECT{pad, midY - S(52), width - pad, midY - S(20)},
                           theme::Font().icon, g_notch.cMuted, 1);
            DrawNotchLabel(dc, L"Nothing copied yet",
                           RECT{pad, midY - S(18), width - pad, midY + S(8)},
                           g_notch.calmBody, g_notch.cSecondary, 1);
            DrawNotchLabel(dc, L"Copy text, an image or files and it will appear here.",
                           RECT{pad, midY + S(10), width - pad, midY + S(32)},
                           g_notch.calmMeta, g_notch.cMuted, 1);
        } else {
            DrawNotchLabel(dc, L"Nothing matches.",
                           RECT{pad, midY - S(16), width - pad, midY + S(16)},
                           g_notch.calmBody, g_notch.cMuted, 1);
        }
        return;
    }

    // Viewer layout: large preview of the selected clip on the left (text
    // centered in its tile), info + Copy/Pin/Delete on the right, and a
    // thumbnail strip below. Hovering/clicking a thumbnail selects it;
    // clicking copies it.
    int previewH = S(150);
    int previewW = S(300);
    RECT previewTile{pad, contentY, pad + previewW, contentY + previewH};
    int previewIdx = -1;
    for (int i : idxs) {
        if (ActionHot(A_ClipCopy, i)) { previewIdx = i; break; }
    }
    if (previewIdx < 0 && g_notch.clipPreview >= 0 &&
        std::find(idxs.begin(), idxs.end(), g_notch.clipPreview) != idxs.end()) {
        previewIdx = g_notch.clipPreview;
    }
    if (previewIdx < 0) previewIdx = idxs[0];
    g_notch.clipPreview = previewIdx;
    ClipItem& pc = g_notch.clips[static_cast<size_t>(previewIdx)];
    auto firstLine = [](const std::wstring& t) {
        std::wstring f = t.substr(0, t.find_first_of(L"\r\n"));
        for (auto& ch : f) if (ch == L'\t') ch = L' ';
        return Trim(f);
    };
    auto drawCenteredFit = [&](const std::wstring& s, const RECT& rc, HFONT f, COLORREF col) {
        HDC mdc = GetDC(g_notch.hwnd);
        HGDIOBJ o = SelectObject(mdc, f);
        SIZE sz{};
        GetTextExtentPoint32W(mdc, s.c_str(), static_cast<int>(s.size()), &sz);
        SelectObject(mdc, o);
        ReleaseDC(g_notch.hwnd, mdc);
        int tw = static_cast<int>(sz.cx);
        int aw = rc.right - rc.left;
        if (tw <= aw) {
            int lx = rc.left + (aw - tw) / 2;
            DrawNotchLabel(dc, s, RECT{lx, rc.top, lx + tw + S(16), rc.bottom}, f, col, 0);
        } else {
            DrawNotchLabel(dc, s, rc, f, col, 1);
        }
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
            g.DrawImage(bmp, Gdiplus::Rect(rc.left - (dw - pw) / 2, rc.top - (dh - ph) / 2, dw, dh));
        }
    };
    auto drawDocIcon = [&](const RECT& rc) {
        int w = S(24), hgt = S(32), fold = S(8);
        int x0 = (rc.left + rc.right) / 2 - w / 2;
        int y0 = (rc.top + rc.bottom) / 2 - hgt / 2;
        Gdiplus::Graphics g(dc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        Gdiplus::Pen pen(ToGdiColor(g_notch.cSecondary), static_cast<Gdiplus::REAL>(std::max(1, S(2))));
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
        foldPath.AddLine(Gdiplus::Point(x0 + w - fold, y0), Gdiplus::Point(x0 + w - fold, y0 + fold));
        foldPath.AddLine(Gdiplus::Point(x0 + w - fold, y0 + fold), Gdiplus::Point(x0 + w, y0 + fold));
        g.DrawPath(&pen, &foldPath);
        g.DrawLine(&pen, Gdiplus::Point(x0 + S(5), y0 + S(15)), Gdiplus::Point(x0 + w - S(5), y0 + S(15)));
        g.DrawLine(&pen, Gdiplus::Point(x0 + S(5), y0 + S(21)), Gdiplus::Point(x0 + w - S(9), y0 + S(21)));
    };
    // Large preview tile (becomes the inline add field while adding).
    if (g_notch.clipEditAdd) {
        theme::FillRound(dc, previewTile, S(12), g_notch.cRaisedHover);
        theme::StrokeRound(dc, previewTile, S(12), kBlue, 1.2f);
        int savedDC3 = SaveDC(dc);
        HRGN tileClip = CreateRoundRectRgn(previewTile.left, previewTile.top, previewTile.right + 1,
                                           previewTile.bottom + 1, S(24), S(24));
        SelectClipRgn(dc, tileClip);
        HDC mdc2 = GetDC(g_notch.hwnd);
        HGDIOBJ mold2 = SelectObject(mdc2, g_notch.calmBody);
        auto textW2 = [&](const std::wstring& s) {
            SIZE sz{};
            GetTextExtentPoint32W(mdc2, s.c_str(), static_cast<int>(s.size()), &sz);
            return static_cast<int>(sz.cx);
        };
        bool emptyDraft = g_notch.clipEditText.empty();
        std::wstring disp = emptyDraft ? L"Type text, then press Enter" : g_notch.clipEditText;
        int totalW = textW2(disp);
        int caretW2 = emptyDraft ? 0 : textW2(g_notch.clipEditText.substr(
                                             0, static_cast<size_t>(g_notch.clipEditCaret)));
        SelectObject(mdc2, mold2);
        ReleaseDC(g_notch.hwnd, mdc2);
        int centerX = (previewTile.left + previewTile.right) / 2;
        int startX = centerX - totalW / 2;
        DrawNotchLabel(dc, disp,
                       RECT{startX, previewTile.top, startX + totalW + S(20), previewTile.bottom},
                       g_notch.calmBody, emptyDraft ? g_notch.cMuted : g_notch.cText, 0);
        if ((GetTickCount64() / 530) % 2 == 0) {
            int ccx = emptyDraft ? startX : startX + caretW2;
            int cyMid = (previewTile.top + previewTile.bottom) / 2;
            theme::FillSolid(dc, RECT{ccx, cyMid - S(7), ccx + 1, cyMid + S(7)}, g_notch.cText);
        }
        RestoreDC(dc, savedDC3);
        DeleteObject(tileClip);
    } else if (pc.kind == 1) {
        Gdiplus::Bitmap* bmp = loadThumb(pc.text);
        if (bmp) {
            drawCover(bmp, previewTile, S(12));
        } else {
            theme::FillRound(dc, previewTile, S(12), g_notch.cRaised);
            drawDocIcon(previewTile);
        }
        if (!pc.extra.empty()) {
            std::wstring dims = pc.extra;
            for (auto& ch : dims) if (ch == L'x') ch = L'\xD7';
            SIZE dsz = theme::MeasureText(dc, dims, g_notch.calmMeta);
            int chipW = S(dsz.cx) + S(16), chipH = S(18);
            RECT chip{previewTile.left + S(8), previewTile.bottom - S(8) - chipH,
                      previewTile.left + S(8) + chipW, previewTile.bottom - S(8)};
            theme::FillRound(dc, chip, chipH / 2, RGB(0x10, 0x10, 0x12));
            DrawNotchLabel(dc, dims, chip, g_notch.calmMeta, RGB(0xDD, 0xDD, 0xE0), 1);
        }
    } else if (pc.kind == 2) {
        theme::FillRound(dc, previewTile, S(12), g_notch.cRaised);
        drawDocIcon(previewTile);
    } else {
        theme::FillRound(dc, previewTile, S(12), g_notch.cRaised);
        DrawTextLines(dc, pc.text,
                      RECT{previewTile.left + S(16), previewTile.top + S(10),
                           previewTile.right - S(16), previewTile.bottom - S(10)},
                      g_notch.calmBody, g_notch.cText, S(19), true);
    }
    // Info column.
    int infoX = previewTile.right + S(16);
    int infoR = width - pad;
    const wchar_t* tag = pc.kind == 1 ? L"IMAGE" : (pc.kind == 2 ? L"FILE" : L"TEXT");
    std::wstring kindLine = tag;
    if (pc.pinned) kindLine += L" \xB7 Pinned";
    if (g_notch.clipEditAdd) kindLine = L"NEW CLIP";
    DrawNotchLabel(dc, kindLine, RECT{infoX, contentY, infoR, contentY + S(20)},
                   g_notch.calmMeta, g_notch.cMuted, 0);
    std::wstring title = pc.kind == 0 ? firstLine(pc.text) : FileNameOf(pc.text);
    if (title.empty()) title = pc.text;
    if (g_notch.clipEditAdd) title = L"Add text";
    DrawNotchLabel(dc, title, RECT{infoX, contentY + S(20), infoR, contentY + S(52)},
                   SerifFont(), g_notch.cText, 0);
    std::wstring meta;
    if (pc.kind == 1) {
        meta = pc.extra;
        for (auto& ch : meta) if (ch == L'x') ch = L'\xD7';
        if (!meta.empty()) meta += L" pixels";
    } else if (pc.kind == 2) {
        size_t slash = pc.text.find_last_of(L"\\/");
        std::wstring folder = slash == std::wstring::npos ? pc.extra : pc.text.substr(0, slash);
        size_t prev = folder.find_last_of(L"\\/");
        std::wstring fname = prev == std::wstring::npos ? folder : folder.substr(prev + 1);
        meta = fname.empty() ? pc.extra : fname + L" \xB7 " + pc.extra;
    } else {
        int lineCount = 1;
        for (auto ch : pc.text) if (ch == L'\n') ++lineCount;
        meta = L"Text \xB7 " + std::to_wstring(pc.text.size()) +
               (pc.text.size() == 1 ? L" character \xB7 " : L" characters \xB7 ") +
               std::to_wstring(lineCount) + (lineCount == 1 ? L" line" : L" lines");
    }
    if (g_notch.clipEditAdd) meta = L"Press Enter to add \xB7 Esc to cancel";
    DrawNotchLabel(dc, meta, RECT{infoX, contentY + S(54), infoR, contentY + S(74)},
                   g_notch.calmMeta, g_notch.cMuted, 0);
    if (!g_notch.clipEditAdd) {
        int btnY = contentY + previewH - S(28);
        Btn(dc, RECT{infoX, btnY, infoX + S(96), btnY + S(28)}, L"Copy", A_ClipCopy, previewIdx, 1);
        Btn(dc, RECT{infoX + S(104), btnY, infoX + S(180), btnY + S(28)},
            pc.pinned ? L"Pinned" : L"Pin", A_ClipPin, previewIdx, 0);
        Btn(dc, RECT{infoX + S(188), btnY, infoX + S(272), btnY + S(28)}, L"Delete", A_ClipDel, previewIdx, 2);
    }

    // Thumbnail strip.
    int stripY = contentY + previewH + S(14);
    int thumbW = S(96), thumbH = S(60), thumbGap = S(8);
    int visibleThumbs = std::max(1, (width - pad - pad + thumbGap) / (thumbW + thumbGap));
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
        bool hot = ActionHot(A_ClipCopy, i) || ActionHot(A_ClipPin, i) || ActionHot(A_ClipDel, i);
        bool selected = i == previewIdx;
        if (c.kind == 1) {
            Gdiplus::Bitmap* bmp = loadThumb(c.text);
            if (bmp) {
                drawCover(bmp, thumb, S(10));
            } else {
                theme::FillRound(dc, thumb, S(10), hot ? g_notch.cRaisedHover : g_notch.cRaised);
                drawDocIcon(thumb);
            }
        } else if (c.kind == 2) {
            theme::FillRound(dc, thumb, S(10), hot ? g_notch.cRaisedHover : g_notch.cRaised);
            drawDocIcon(thumb);
        } else {
            theme::FillRound(dc, thumb, S(10), hot ? g_notch.cRaisedHover : g_notch.cRaised);
            drawCenteredFit(firstLine(c.text),
                            RECT{thumb.left + S(6), thumb.top + S(4), thumb.right - S(6), thumb.bottom - S(4)},
                            g_notch.calmMeta, g_notch.cSecondary);
        }
        if (selected) {
            theme::StrokeRound(dc, thumb, S(10), kBlue, 1.5f);
        } else if (hot) {
            theme::StrokeRound(dc, thumb, S(10), g_notch.cMuted, 1.0f);
        }
        if (c.pinned && !hot) {
            int r = S(8);
            int bcx = thumb.right - S(5) - r, bcy = thumb.top + S(5) + r;
            theme::FillEllipse(dc, RECT{bcx - r, bcy - r, bcx + r, bcy + r}, RGB(0x16, 0x16, 0x1A));
            DrawNotchLabel(dc, L"\x2605", RECT{bcx - r, bcy - r, bcx + r, bcy + r},
                           g_notch.calmMeta, kBlue, 1);
        }
        RegAction(thumb, A_ClipCopy, i);
    }
    // Horizontal scrollbar under the strip (draggable; wheel also scrolls).
    if (maxScroll > 0) {
        int sbY = stripY + thumbH + S(6);
        RECT track{pad, sbY, width - pad, sbY + S(4)};
        theme::FillRound(dc, track, S(2), g_notch.cHairline);
        int trackW = track.right - track.left;
        int sbThumbW = std::max(S(28), trackW * visibleThumbs / std::max(1, static_cast<int>(idxs.size())));
        int sbThumbX = track.left + (trackW - sbThumbW) * g_notch.clipScroll / maxScroll;
        RECT sbThumb{sbThumbX, track.top, sbThumbX + sbThumbW, track.bottom};
        theme::FillRound(dc, sbThumb, S(2), g_notch.cMuted);
        RegAction(track, A_ClipScrollTrack, 0);
    }
}

void PaintFiles(HDC dc, int width, int height) {
    int pad = S(18);
    int bottom = height - S(12);
    DrawNotchLabel(dc, L"File tray", RECT{pad, S(48), pad + S(240), S(78)}, SerifFont(), g_notch.cText, 0);
    DrawNotchLabel(dc, L"Drop files on the island to park them here", RECT{pad + S(150), S(54), width - pad - S(180), S(74)},
                   g_notch.calmMeta, g_notch.cMuted, 0);
    int y = S(86);
    if (g_notch.fileTray.empty()) {
        DrawNotchLabel(dc, L"Nothing parked yet. Drag a file onto the island.",
                       RECT{pad, y + S(60), width - pad, y + S(100)}, g_notch.calmMeta, g_notch.cMuted, 1);
        return;
    }
    int rowH = S(48), rowGap = S(6);
    int visible = std::max(1, (bottom - y) / (rowH + rowGap));
    if (g_notch.fileScroll > static_cast<int>(g_notch.fileTray.size()) - visible)
        g_notch.fileScroll = std::max(0, static_cast<int>(g_notch.fileTray.size()) - visible);
    if (g_notch.fileScroll < 0) g_notch.fileScroll = 0;
    for (int vi = 0; vi < visible; ++vi) {
        int i = g_notch.fileScroll + vi;
        if (i >= static_cast<int>(g_notch.fileTray.size())) break;
        std::wstring path = g_notch.fileTray[static_cast<size_t>(i)];
        RECT row{pad, y + vi * (rowH + rowGap), width - pad, y + vi * (rowH + rowGap) + rowH};
        if (ActionHot(A_FileOpen, i)) theme::FillRound(dc, row, S(10), RGB(0x14, 0x14, 0x14));
        RECT icon{row.left + S(10), row.top + S(10), row.left + S(10) + S(28), row.bottom - S(10)};
        theme::FillRound(dc, icon, S(7), RGB(0x1C, 0x1C, 0x1E));
        DrawNotchLabel(dc, L"\x25A6", icon, theme::Font().icon, g_notch.cSecondary, 1);
        DrawNotchLabel(dc, FileNameOf(path),
                       RECT{icon.right + S(10), row.top + S(3), row.right - S(210), row.top + S(26)},
                       g_notch.calmBodyBold, g_notch.cText, 0);
        DrawNotchLabel(dc, path, RECT{icon.right + S(10), row.top + S(26), row.right - S(210), row.bottom - S(3)},
                       g_notch.calmMeta, g_notch.cMuted, 0);
        RegAction(row, A_FileOpen, i);
        Btn(dc, RECT{row.right - S(206), row.top + S(11), row.right - S(138), row.bottom - S(11)},
            L"Open", A_FileOpen, i, 1);
        Btn(dc, RECT{row.right - S(132), row.top + S(11), row.right - S(62), row.bottom - S(11)},
            L"Folder", A_FileCopy, i, 0);
        Btn(dc, RECT{row.right - S(56), row.top + S(11), row.right - S(8), row.bottom - S(11)},
            L"×", A_FileDel, i, 2);
    }
}

void PaintPlan(HDC dc, int width, int height) {
    int pad = S(18);
    int bottom = height - S(12);
    const wchar_t* tabs[3] = {TrWord(13), TrWord(14), TrWord(15)};
    {
        RECT segR{pad, S(48), pad + S(330), S(48) + S(30)};
        theme::FillRound(dc, segR, S(15), RGB(0x1C, 0x1C, 0x1E));
        int segW = (segR.right - segR.left - S(4)) / 3;
        for (int i = 0; i < 3; ++i) {
            RECT seg{segR.left + S(2) + i * segW, segR.top + S(2), segR.left + S(2) + (i + 1) * segW, segR.bottom - S(2)};
            bool on = g_notch.planTab == i;
            if (on) theme::FillRound(dc, seg, S(13), RGB(0xFF, 0xFF, 0xFF));
            DrawNotchLabel(dc, tabs[i], seg, on ? g_notch.calmBodyBold : g_notch.calmBody,
                           on ? RGB(0x08, 0x08, 0x08) : g_notch.cSecondary, 1);
            RegAction(seg, A_PlanTab, i);
        }
    }
    int y = S(92);
    int addY = bottom - S(34);
    auto addPill = [&](const wchar_t* label, int kind) {
        RECT add{pad, addY, width - pad, addY + S(30)};
        theme::FillRound(dc, add, S(15), RGB(0x1C, 0x1C, 0x1E));
        DrawNotchLabel(dc, label, RECT{add.left + S(16), add.top, add.right - S(16), add.bottom},
                       g_notch.calmBody, g_notch.cSecondary, 0);
        RegAction(add, kind, 0);
    };
    if (g_notch.planTab == 0) {
        addPill(L"+  Add a task...", A_TaskAdd);
        if (g_notch.tasks.empty()) {
            DrawNotchLabel(dc, L"No tasks yet. Add today's top three.",
                           RECT{pad, y + S(40), width - pad, y + S(70)}, g_notch.calmMeta, g_notch.cMuted, 1);
            return;
        }
        int rowH = S(40), rowGap = S(4);
        int visible = std::max(1, (addY - y - S(6)) / (rowH + rowGap));
        if (g_notch.planScroll > static_cast<int>(g_notch.tasks.size()) - visible)
            g_notch.planScroll = std::max(0, static_cast<int>(g_notch.tasks.size()) - visible);
        if (g_notch.planScroll < 0) g_notch.planScroll = 0;
        for (int vi = 0; vi < visible; ++vi) {
            int i = g_notch.planScroll + vi;
            if (i >= static_cast<int>(g_notch.tasks.size())) break;
            TaskItem& t = g_notch.tasks[static_cast<size_t>(i)];
            RECT row{pad, y + vi * (rowH + rowGap), width - pad, y + vi * (rowH + rowGap) + rowH};
            if (ActionHot(A_TaskToggle, i)) theme::FillRound(dc, row, S(10), RGB(0x14, 0x14, 0x14));
            RECT box{row.left + S(8), row.top + S(10), row.left + S(8) + S(20), row.top + S(10) + S(20)};
            if (t.done) {
                theme::FillRound(dc, box, S(10), kBlue);
                DrawNotchLabel(dc, L"✓", box, g_notch.calmBodyBold, RGB(255, 255, 255), 1);
            } else {
                theme::StrokeRound(dc, box, S(10), g_notch.cMuted, 1.5f);
            }
            RegAction(box, A_TaskToggle, i);
            DrawNotchLabel(dc, t.text, RECT{box.right + S(10), row.top, row.right - S(50), row.bottom},
                           g_notch.calmBody, t.done ? g_notch.cMuted : g_notch.cText, 0);
            RegAction(RECT{box.right + S(10), row.top, row.right - S(50), row.bottom}, A_TaskToggle, i);
            Btn(dc, RECT{row.right - S(42), row.top + S(7), row.right - S(8), row.bottom - S(7)},
                L"×", A_TaskDel, i, 2);
        }
        return;
    }
    if (g_notch.planTab == 1) {
        addPill(L"+  Add a note...", A_NoteAdd);
        if (g_notch.notes.empty()) {
            DrawNotchLabel(dc, L"No notes yet. Jot things down here.",
                           RECT{pad, y + S(40), width - pad, y + S(70)}, g_notch.calmMeta, g_notch.cMuted, 1);
            return;
        }
        int rowH = S(40), rowGap = S(4);
        int visible = std::max(1, (addY - y - S(6)) / (rowH + rowGap));
        if (g_notch.planScroll > static_cast<int>(g_notch.notes.size()) - visible)
            g_notch.planScroll = std::max(0, static_cast<int>(g_notch.notes.size()) - visible);
        if (g_notch.planScroll < 0) g_notch.planScroll = 0;
        for (int vi = 0; vi < visible; ++vi) {
            int i = g_notch.planScroll + vi;
            if (i >= static_cast<int>(g_notch.notes.size())) break;
            RECT row{pad, y + vi * (rowH + rowGap), width - pad, y + vi * (rowH + rowGap) + rowH};
            if (ActionHot(A_NoteCopy, i)) theme::FillRound(dc, row, S(10), RGB(0x14, 0x14, 0x14));
            DrawNotchLabel(dc, g_notch.notes[static_cast<size_t>(i)],
                           RECT{row.left + S(12), row.top, row.right - S(50), row.bottom},
                           g_notch.calmBody, g_notch.cText, 0);
            RegAction(row, A_NoteCopy, i);
            Btn(dc, RECT{row.right - S(42), row.top + S(7), row.right - S(8), row.bottom - S(7)},
                L"×", A_NoteDel, i, 2);
        }
        return;
    }
    addPill(L"+  Add an event...  (18:30 Dentist)", A_EventAdd);
    if (g_notch.events.empty()) {
        DrawNotchLabel(dc, L"No events yet. Try: tomorrow 9:00 Standup",
                       RECT{pad, y + S(40), width - pad, y + S(70)}, g_notch.calmMeta, g_notch.cMuted, 1);
        return;
    }
    int rowH = S(40), rowGap = S(4);
    int visible = std::max(1, (addY - y - S(6)) / (rowH + rowGap));
    if (g_notch.planScroll > static_cast<int>(g_notch.events.size()) - visible)
        g_notch.planScroll = std::max(0, static_cast<int>(g_notch.events.size()) - visible);
    if (g_notch.planScroll < 0) g_notch.planScroll = 0;
    for (int vi = 0; vi < visible; ++vi) {
        int i = g_notch.planScroll + vi;
        if (i >= static_cast<int>(g_notch.events.size())) break;
        EventItem& e = g_notch.events[static_cast<size_t>(i)];
        RECT row{pad, y + vi * (rowH + rowGap), width - pad, y + vi * (rowH + rowGap) + rowH};
        if (ActionHot(A_EventDel, i)) theme::FillRound(dc, row, S(10), RGB(0x14, 0x14, 0x14));
        wchar_t buf[48]{};
        swprintf_s(buf, L"%02d-%02d %02d:%02d", e.when.wMonth, e.when.wDay, e.when.wHour, e.when.wMinute);
        DrawNotchLabel(dc, buf, RECT{row.left + S(12), row.top, row.left + S(150), row.bottom},
                       g_notch.calmMetaBold, g_notch.cSecondary, 0);
        DrawNotchLabel(dc, e.title, RECT{row.left + S(160), row.top, row.right - S(50), row.bottom},
                       g_notch.calmBody, g_notch.cText, 0);
        Btn(dc, RECT{row.right - S(42), row.top + S(7), row.right - S(8), row.bottom - S(7)},
            L"×", A_EventDel, i, 2);
    }
}

void PaintWeather(HDC dc, int width, int height) {
    int pad = S(18);
    (void)height;
    DrawNotchLabel(dc, L"Weather", RECT{pad, S(48), pad + S(200), S(78)}, SerifFont(), g_notch.cText, 0);
    Btn(dc, RECT{width - pad - S(196), S(50), width - pad - S(104), S(50) + S(28)}, L"Refresh", A_WeatherRefresh, 0, 0);
    Btn(dc, RECT{width - pad - S(96), S(50), width - pad, S(50) + S(28)}, L"City…", A_WeatherCity, 0, 0);
    if (g_notch.weatherLoading) {
        DrawNotchLabel(dc, L"Updating weather…", RECT{pad, S(110), width - pad, S(150)},
                       g_notch.calmBody, g_notch.cSecondary, 1);
        return;
    }
    if (!g_weatherOkOut) {
        DrawTextLines(dc, L"No weather yet — check your connection, or set a city.",
                      RECT{pad, S(104), width - pad, S(180)}, g_notch.calmMeta, g_notch.cMuted, S(18));
        return;
    }
    DrawNotchLabel(dc, g_weatherCityOut.empty() ? L"Auto-detected" : g_weatherCityOut,
                   RECT{pad, S(88), pad + S(320), S(118)}, SerifFont(), g_notch.cText, 0);
    wchar_t tempBuf[32]{};
    swprintf_s(tempBuf, L"%.1f°C", g_weatherTempOut);
    DrawNotchLabel(dc, tempBuf, RECT{pad, S(118), pad + S(260), S(178)}, g_notch.serifBig, g_notch.cText, 0);
    DrawNotchLabel(dc, WeatherConditionName(g_weatherCodeOut),
                   RECT{pad + S(250), S(130), width - pad, S(158)}, SerifFont(), g_notch.cSecondary, 0);
    wchar_t windBuf[80]{};
    swprintf_s(windBuf, L"Wind %.0f km/h · %s", g_weatherWindOut, g_weatherDayOut ? L"Day" : L"Night");
    DrawNotchLabel(dc, windBuf, RECT{pad + S(250), S(160), width - pad, S(182)}, g_notch.calmMeta, g_notch.cMuted, 0);
    DrawNotchLabel(dc, L"Open-Meteo · free, no key · updates every 30 min",
                   RECT{pad, S(196), width - pad, S(216)}, g_notch.calmMeta, g_notch.cMuted, 0);
}

void PaintVolume(HDC dc, int width, int height) {
    int pad = S(18);
    int bottom = height - S(12);
    DrawNotchLabel(dc, L"Sound", RECT{pad, S(48), pad + S(200), S(78)}, SerifFont(), g_notch.cText, 0);
    Btn(dc, RECT{width - pad - S(86), S(50), width - pad, S(50) + S(28)}, L"Refresh", A_WeatherRefresh, 1, 0);
    int sliderX = pad + S(210);
    int sliderW = S(210);
    int pctX = sliderX + sliderW + S(10);
    int pillX = pctX + S(52);
    int pillW = width - pad - pillX;
    DrawNotchLabel(dc, L"Volume", RECT{sliderX, S(84), sliderX + sliderW, S(102)}, g_notch.calmMeta, g_notch.cMuted, 1);
    DrawNotchLabel(dc, L"Device", RECT{pillX, S(84), pillX + pillW, S(102)}, g_notch.calmMeta, g_notch.cMuted, 1);
    int y = S(108);
    DrawNotchLabel(dc, L"▾  System", RECT{pad, y, pad + S(180), y + S(24)}, g_notch.calmBodyBold, g_notch.cText, 0);
    y += S(28);
    auto devicePill = [&](const RECT& r, const std::wstring& text, int kind, int param, bool danger) {
        theme::FillRound(dc, r, S(9), RGB(0x12, 0x12, 0x12));
        theme::StrokeRound(dc, r, S(9), g_notch.cHairline);
        DrawNotchLabel(dc, text, RECT{r.left + S(10), r.top, r.right - S(10), r.bottom},
                       g_notch.calmMeta, danger ? RGB(0xF0, 0x4C, 0x4C) : g_notch.cSecondary, 0);
        if (kind != A_None) RegAction(r, kind, param);
    };
    // Output (master)
    {
        RECT row{pad, y, width - pad, y + S(34)};
        DrawHeadphones(dc, RECT{row.left + S(2), row.top + S(4), row.left + S(26), row.bottom - S(4)}, g_notch.cText);
        DrawNotchLabel(dc, L"Output", RECT{row.left + S(32), row.top, row.left + S(150), row.bottom},
                       g_notch.calmBodyBold, g_notch.cText, 0);
        float level = 0.0f;
        bool mute = false;
        if (g_notch.masterVol) {
            g_notch.masterVol->GetMasterVolumeLevelScalar(&level);
            BOOL m = FALSE;
            g_notch.masterVol->GetMute(&m);
            mute = m != FALSE;
        }
        RECT track{sliderX, row.top + S(14), sliderX + sliderW, row.top + S(20)};
        SliderDraw(dc, track, level, kGreen);
        RegAction(track, A_VolMaster, 0);
        wchar_t pct[16]{};
        swprintf_s(pct, L"%d%%", static_cast<int>(level * 100.0f + 0.5f));
        DrawNotchLabel(dc, pct, RECT{pctX, row.top, pctX + S(48), row.bottom}, g_notch.calmMetaBold, g_notch.cMuted, 0);
        std::wstring dev = g_notch.outputDevice.empty() ? L"Default output" : g_notch.outputDevice;
        devicePill(RECT{pillX, row.top + S(3), pillX + pillW, row.bottom - S(3)}, dev, A_VolMute, 0, mute);
        y += S(34) + S(6);
    }
    // Input (capture master)
    if (g_notch.captureVol) {
        RECT row{pad, y, width - pad, y + S(34)};
        DrawNotchLabel(dc, L"\x25CF", RECT{row.left + S(2), row.top, row.left + S(26), row.bottom},
                       g_notch.calmMeta, g_notch.cText, 1);
        DrawNotchLabel(dc, L"Input", RECT{row.left + S(32), row.top, row.left + S(150), row.bottom},
                       g_notch.calmBodyBold, g_notch.cText, 0);
        float level = 0.0f;
        bool mute = false;
        g_notch.captureVol->GetMasterVolumeLevelScalar(&level);
        BOOL m = FALSE;
        g_notch.captureVol->GetMute(&m);
        mute = m != FALSE;
        RECT track{sliderX, row.top + S(14), sliderX + sliderW, row.top + S(20)};
        SliderDraw(dc, track, level, kGreen);
        RegAction(track, A_VolCapture, 0);
        wchar_t pct[16]{};
        swprintf_s(pct, L"%d%%", static_cast<int>(level * 100.0f + 0.5f));
        DrawNotchLabel(dc, pct, RECT{pctX, row.top, pctX + S(48), row.bottom}, g_notch.calmMetaBold, g_notch.cMuted, 0);
        std::wstring dev = g_notch.inputDevice.empty() ? L"Default input" : g_notch.inputDevice;
        devicePill(RECT{pillX, row.top + S(3), pillX + pillW, row.bottom - S(3)}, dev, A_VolCaptureMute, 0, mute);
        y += S(34) + S(10);
    }
    DrawNotchLabel(dc, L"▾  Applications", RECT{pad, y, pad + S(220), y + S(24)}, g_notch.calmBodyBold, g_notch.cText, 0);
    DrawNotchLabel(dc, L"Output", RECT{pillX, y, pillX + pillW, y + S(24)}, g_notch.calmMeta, g_notch.cMuted, 1);
    y += S(28);
    if (g_notch.volSessions.empty()) {
        DrawNotchLabel(dc, g_notch.volLoaded ? L"No app audio sessions right now." : L"Loading audio sessions…",
                       RECT{pad, y + S(20), width - pad, y + S(52)}, g_notch.calmMeta, g_notch.cMuted, 1);
        return;
    }
    int rowH = S(36), rowGap = S(4);
    int visible = std::max(1, (bottom - y) / (rowH + rowGap));
    if (g_notch.volScroll > static_cast<int>(g_notch.volSessions.size()) - visible)
        g_notch.volScroll = std::max(0, static_cast<int>(g_notch.volSessions.size()) - visible);
    if (g_notch.volScroll < 0) g_notch.volScroll = 0;
    for (int vi = 0; vi < visible; ++vi) {
        int si = g_notch.volScroll + vi;
        if (si >= static_cast<int>(g_notch.volSessions.size())) break;
        VolSession& vs = g_notch.volSessions[static_cast<size_t>(si)];
        RECT row{pad, y + vi * (rowH + rowGap), width - pad, y + vi * (rowH + rowGap) + rowH};
        if (vs.icon) {
            DrawIconEx(dc, row.left + S(4), row.top + S(9), vs.icon, S(18), S(18), 0, nullptr, DI_NORMAL);
        }
        DrawNotchLabel(dc, vs.name, RECT{row.left + S(28), row.top, row.left + S(180), row.bottom},
                       g_notch.calmBodyBold, g_notch.cText, 0);
        RECT track{sliderX, row.top + S(15), sliderX + sliderW, row.top + S(21)};
        SliderDraw(dc, track, vs.level, kGreen);
        RegAction(track, A_VolSession, si);
        wchar_t pct[16]{};
        swprintf_s(pct, L"%d%%", static_cast<int>(vs.level * 100.0f + 0.5f));
        DrawNotchLabel(dc, pct, RECT{pctX, row.top, pctX + S(48), row.bottom}, g_notch.calmMetaBold, g_notch.cMuted, 0);
        devicePill(RECT{pillX, row.top + S(4), pillX + pillW, row.bottom - S(4)},
                   vs.muted ? L"Muted" : L"Default", A_VolSessionMute, si, vs.muted);
    }
}

void PaintAgents(HDC dc, int width, int height) {
    int pad = S(18);
    int bottom = height - S(12);
    DrawNotchLabel(dc, L"Agents", RECT{pad, S(46), pad + S(200), S(76)}, SerifFont(), g_notch.cText, 0);
    {
        std::wstring run = L"Running on 127.0.0.1:47831";
        SIZE ts = theme::MeasureText(dc, run, g_notch.calmMeta);
        int tx = width - pad - ts.cx - S(18);
        int dotR = S(3);
        int cy = S(60);
        theme::FillEllipse(dc, RECT{tx - S(12), cy - dotR, tx - S(12) + dotR * 2, cy + dotR}, kGreen);
        DrawNotchLabel(dc, run, RECT{tx, S(48), width - pad, S(72)}, g_notch.calmMeta, g_notch.cSecondary, 0);
    }
    // Three step cards.
    {
        const wchar_t* steps[3] = {L"Copy the prompt", L"Paste it into your agent", L"Watch it work here"};
        int gap = S(8);
        int sw = (width - pad * 2 - gap * 2) / 3;
        int sy = S(82);
        for (int i = 0; i < 3; ++i) {
            RECT card{pad + i * (sw + gap), sy, pad + i * (sw + gap) + sw, sy + S(42)};
            theme::FillRound(dc, card, S(10), RGB(0x14, 0x14, 0x14));
            wchar_t num[4]{};
            swprintf_s(num, L"%d", i + 1);
            DrawNotchLabel(dc, num, RECT{card.left + S(12), card.top, card.left + S(36), card.bottom},
                           SerifFont(), kBlue, 0);
            DrawNotchLabel(dc, steps[i], RECT{card.left + S(34), card.top, card.right - S(10), card.bottom},
                           g_notch.calmBody, g_notch.cText, 0);
        }
    }
    int y = S(138);
    if (!g_notch.agents.empty()) {
        Btn(dc, RECT{width - pad - S(76), y - S(4), width - pad, y - S(4) + S(26)}, L"Clear", A_AgentClear, 0, 2);
    }
    if (g_notch.agents.empty()) {
        RECT card{pad, y + S(8), pad + S(380), y + S(8) + S(76)};
        theme::FillRound(dc, card, S(12), RGB(0x1C, 0x1C, 0x1E));
        DrawNotchLabel(dc, L"No agent connected yet", RECT{card.left + S(16), card.top + S(10), card.right - S(16), card.top + S(34)},
                       g_notch.calmBodyBold, g_notch.cText, 0);
        DrawTextLines(dc, L"Follow the three steps and your agent gets a buddy here that tells you what it's doing.",
                      RECT{card.left + S(16), card.top + S(36), card.right - S(16), card.bottom - S(8)},
                      g_notch.calmMeta, g_notch.cSecondary, S(17));
        Btn(dc, RECT{width - pad - S(150), bottom - S(38), width - pad, bottom - S(8)},
            L"Copy prompt", A_CopyAgentPrompt, 0, 3);
        return;
    }
    y += S(6);
    int rowH = S(52), rowGap = S(6);
    int visible = std::max(1, (bottom - y) / (rowH + rowGap));
    if (g_notch.agentScroll > static_cast<int>(g_notch.agents.size()) - visible)
        g_notch.agentScroll = std::max(0, static_cast<int>(g_notch.agents.size()) - visible);
    if (g_notch.agentScroll < 0) g_notch.agentScroll = 0;
    for (int vi = 0; vi < visible; ++vi) {
        int i = g_notch.agentScroll + vi;
        if (i >= static_cast<int>(g_notch.agents.size())) break;
        AgentItem& a = g_notch.agents[static_cast<size_t>(i)];
        RECT row{pad, y + vi * (rowH + rowGap), width - pad, y + vi * (rowH + rowGap) + rowH};
        if (ActionHot(A_AgentOpen, i)) theme::FillRound(dc, row, S(10), RGB(0x14, 0x14, 0x14));
        COLORREF chipColor = kBlue;
        if (a.status.find(L"wait") != std::wstring::npos || a.status.find(L"permission") != std::wstring::npos)
            chipColor = RGB(0xF0, 0xA0, 0x3C);
        else if (a.status.find(L"done") != std::wstring::npos) chipColor = kGreen;
        else if (a.status.find(L"error") != std::wstring::npos) chipColor = RGB(0xF0, 0x4C, 0x4C);
        int dotR = S(3);
        theme::FillEllipse(dc, RECT{row.left + S(10), row.top + S(12) - dotR, row.left + S(10) + dotR * 2, row.top + S(12) + dotR},
                           chipColor);
        DrawNotchLabel(dc, a.agent, RECT{row.left + S(22), row.top + S(2), row.left + S(240), row.top + S(26)},
                       g_notch.calmBodyBold, g_notch.cText, 0);
        std::wstring main = !a.title.empty() ? a.title : a.message;
        DrawNotchLabel(dc, main, RECT{row.left + S(22), row.top + S(26), row.right - S(120), row.bottom - S(2)},
                       g_notch.calmMeta, g_notch.cSecondary, 0);
        RECT chip{row.right - S(112), row.top + S(6), row.right - S(12), row.top + S(28)};
        theme::FillRound(dc, chip, S(11), RGB(0x1C, 0x1C, 0x1E));
        DrawNotchLabel(dc, a.status, chip, g_notch.calmMetaBold, chipColor, 1);
        RegAction(row, A_AgentOpen, i);
    }
}

void PaintTranslate(HDC dc, int width, int height) {
    int pad = S(18);
    (void)height;
    DrawNotchLabel(dc, L"Translate", RECT{pad, S(48), pad + S(240), S(78)}, SerifFont(), g_notch.cText, 0);
    int idx = std::clamp(g_notch.transLang, 0, kTransCount - 1);
    Btn(dc, RECT{width - pad - S(180), S(50), width - pad, S(50) + S(28)},
        std::wstring(L"EN → ") + kTransTargetNames[idx] + L" ▸", A_TransLang, 0, 0);
    RECT input{pad, S(92), width - pad, S(92) + S(62)};
    theme::FillRound(dc, input, S(12), RGB(0x12, 0x12, 0x12));
    theme::StrokeRound(dc, input, S(12), g_notch.cHairline);
    std::wstring shown = g_notch.transInput.empty() ? L"Tap here and type text in English…" : g_notch.transInput;
    DrawTextLines(dc, shown, RECT{input.left + S(14), input.top + S(8), input.right - S(14), input.bottom - S(8)},
                  g_notch.calmBody, g_notch.transInput.empty() ? g_notch.cMuted : g_notch.cText, S(18));
    RegAction(input, A_TransInput, 0);
    RECT output{pad, S(166), width - pad, S(166) + S(104)};
    theme::FillRound(dc, output, S(12), RGB(0x12, 0x12, 0x12));
    theme::StrokeRound(dc, output, S(12), g_notch.cHairline);
    DrawNotchLabel(dc, kTransTargetNames[idx], RECT{output.left + S(14), output.top + S(8), output.left + S(220), output.top + S(30)},
                   g_notch.calmMeta, g_notch.cMuted, 0);
    if (!g_notch.transOutput.empty() && !g_notch.transLoading) {
        Btn(dc, RECT{output.right - S(96), output.top + S(6), output.right - S(14), output.top + S(30)},
            L"Copy", A_TransCopy, 0, 1);
    }
    if (!g_notch.transOutput.empty()) {
        DrawTextLines(dc, g_notch.transLoading ? L"Translating…" : g_notch.transOutput,
                      RECT{output.left + S(14), output.top + S(34), output.right - S(14), output.bottom - S(10)},
                      g_notch.calmBody, g_notch.cText, S(18));
    }
    DrawNotchLabel(dc, L"Free via MyMemory · tap the language to cycle",
                   RECT{pad, S(278), width - pad, S(296)}, g_notch.calmMeta, g_notch.cMuted, 0);
}

void PaintCamera(HDC dc, int width, int height) {
    int pad = S(18);
    int bottom = height - S(12);
    DrawNotchLabel(dc, L"Camera", RECT{pad, S(48), pad + S(200), S(78)}, SerifFont(), g_notch.cText, 0);
    if (g_notch.camRunning) {
        Btn(dc, RECT{width - pad - S(186), S(50), width - pad - S(98), S(50) + S(28)}, L"Capture", A_CamCapture, 0, 3);
        Btn(dc, RECT{width - pad - S(90), S(50), width - pad, S(50) + S(28)}, L"Stop", A_CamToggle, 0, 2);
    } else {
        Btn(dc, RECT{width - pad - S(130), S(50), width - pad, S(50) + S(28)}, L"Start camera", A_CamToggle, 0, 1);
    }
    RECT box{pad, S(92), width - pad, bottom - S(24)};
    theme::FillRound(dc, box, S(14), RGB(0x0A, 0x0A, 0x0A));
    theme::StrokeRound(dc, box, S(14), g_notch.cHairline);
    Gdiplus::Bitmap* frame = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_camMutex);
        if (g_camSharedFrame) frame = g_camSharedFrame->Clone(0, 0, g_camSharedFrame->GetWidth(),
                                                              g_camSharedFrame->GetHeight(), PixelFormat32bppARGB);
        if (!g_camSharedError.empty()) g_notch.camError = g_camSharedError;
    }
    if (frame) {
        RoundedClipGuard guard(dc, box, S(14));
        Gdiplus::Graphics& g = guard.g;
        g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        UINT fw = frame->GetWidth(), fh = frame->GetHeight();
        if (fw && fh) {
            double scale = std::min(static_cast<double>(box.right - box.left) / fw,
                                    static_cast<double>(box.bottom - box.top) / fh);
            int dw = static_cast<int>(fw * scale), dh = static_cast<int>(fh * scale);
            int dx = box.left + ((box.right - box.left) - dw) / 2;
            int dy = box.top + ((box.bottom - box.top) - dh) / 2;
            g.DrawImage(frame, Gdiplus::Rect(dx, dy, dw, dh));
        }
        delete frame;
    } else if (g_notch.camRunning) {
        DrawNotchLabel(dc, L"Starting camera…", RECT{box.left, box.top, box.right, box.bottom},
                       g_notch.calmBody, g_notch.cSecondary, 1);
    } else if (!g_notch.camError.empty()) {
        DrawNotchLabel(dc, g_notch.camError, RECT{box.left + S(16), box.top, box.right - S(16), box.bottom},
                       g_notch.calmBody, RGB(0xF0, 0x4C, 0x4C), 1);
    } else {
        DrawNotchLabel(dc, L"Camera", RECT{box.left, box.top + S(30), box.right, box.top + S(90)},
                       SerifFont(), g_notch.cMuted, 1);
        DrawNotchLabel(dc, L"Preview only runs while this screen is open. Capture saves a PNG locally.",
                       RECT{box.left + S(16), box.top + S(100), box.right - S(16), box.bottom - S(20)},
                       g_notch.calmMeta, g_notch.cMuted, 1);
    }
}

void PaintShortcuts(HDC dc, int width, int height) {
    int pad = S(18);
    (void)height;
    DrawNotchLabel(dc, L"Shortcuts", RECT{pad, S(48), pad + S(240), S(78)}, SerifFont(), g_notch.cText, 0);
    Btn(dc, RECT{width - pad - S(150), S(50), width - pad, S(50) + S(28)}, L"Open KeyShorts", A_OpenMain, 0, 1);
    struct Row { const wchar_t* keys; const wchar_t* what; };
    static const Row rows[] = {
        {L"Alt+Space", L"Open the island launcher"},
        {L"Ctrl+Alt+Shift+I", L"Hide / show the island"},
        {L"Hover pill", L"Peek-expand (compact-rest)"},
        {L"Click pill", L"Expand / settle compact"},
        {L"Double-click pill", L"Center island on screen"},
        {L"Drag pill", L"Move along the top edge (saved)"},
        {L"Wheel on nav", L"Flip to previous / next screen"},
        {L"Wheel on a list", L"Scroll clipboard, files, tasks, agents"},
        {L"Drag progress", L"Seek in the current track"},
        {L"Drop files", L"Park files in the tray"},
    };
    int y = S(92);
    for (auto& r : rows) {
        if (y + S(28) > height - S(30)) break;
        DrawNotchLabel(dc, r.keys, RECT{pad, y, pad + S(210), y + S(26)},
                       g_notch.calmMetaBold, g_notch.cText, 0);
        DrawNotchLabel(dc, r.what, RECT{pad + S(230), y, width - pad, y + S(26)},
                       g_notch.calmBody, g_notch.cSecondary, 0);
        theme::FillSolid(dc, RECT{pad, y + S(27), width - pad, y + S(28)}, g_notch.cHairline);
        y += S(28) + S(3);
    }
}

void PaintSettings(HDC dc, int width, int height) {
    int pad = S(18);
    (void)height;
    DrawNotchLabel(dc, L"Settings", RECT{pad, S(46), pad + S(260), S(76)}, SerifFont(), g_notch.cText, 0);
    int y = S(84);
    auto row = [&](const wchar_t* label, const std::wstring& value, int kind, int param) {
        RECT r{pad, y, width - pad, y + S(26)};
        DrawNotchLabel(dc, label, RECT{r.left + S(6), r.top, r.left + S(320), r.bottom},
                       g_notch.calmBody, g_notch.cText, 0);
        RECT pill{r.right - S(176), r.top + S(1), r.right, r.bottom - S(1)};
        theme::FillRound(dc, pill, S(12), RGB(0x1C, 0x1C, 0x1E));
        theme::StrokeRound(dc, pill, S(12), g_notch.cHairline);
        DrawNotchLabel(dc, value, pill, g_notch.calmBody, g_notch.cSecondary, 1);
        RegAction(pill, kind, param);
        theme::FillSolid(dc, RECT{pad, y + S(27), width - pad, y + S(28)}, g_notch.cHairline);
        y += S(26) + S(2);
    };
    const wchar_t* perfNames[4] = {L"Best", L"Balanced", L"Light", L"Still"};
    row(L"Theme", g_notch.settings.light ? L"Light" : L"Dark", A_SetCycle, 0);
    row(L"Performance", perfNames[std::clamp(g_notch.settings.perf, 0, 3)], A_SetCycle, 1);
    row(L"Language", kLangs[std::clamp(g_notch.settings.lang, 0, kLangCount - 1)].name, A_SetCycle, 2);
    row(L"Hide for fullscreen games/films", g_notch.settings.hideFullscreen ? L"On" : L"Off", A_SetToggle, 3);
    row(L"Compact widget: clock", g_notch.settings.wClock ? L"On" : L"Off", A_SetToggle, 4);
    row(L"Compact widget: weather", g_notch.settings.wWeather ? L"On" : L"Off", A_SetToggle, 5);
    row(L"Compact widget: next event", g_notch.settings.wEvent ? L"On" : L"Off", A_SetToggle, 6);
    row(L"Compact widget: music", g_notch.settings.wMusic ? L"On" : L"Off", A_SetToggle, 7);
    std::wstring cityVal = g_notch.settings.city.empty() ? L"Auto (IP)" : g_notch.settings.city;
    row(L"Weather city", cityVal, A_WeatherCity, 1);
    row(L"Island position", L"Center", A_SetCycle, 9);
}

void PaintScreenById(HDC dc, int width, int height, int scr) {
    switch (scr) {
    case SCR_HOME: PaintHome(dc, width, height); break;
    case SCR_MUSIC: PaintMusic(dc, width, height); break;
    case SCR_TIMER: PaintTimer(dc, width, height); break;
    case SCR_CLIP: PaintClipboard(dc, width, height); break;
    case SCR_FILES: PaintFiles(dc, width, height); break;
    case SCR_PLAN: PaintPlan(dc, width, height); break;
    case SCR_WEATHER: PaintWeather(dc, width, height); break;
    case SCR_VOLUME: PaintVolume(dc, width, height); break;
    case SCR_AGENTS: PaintAgents(dc, width, height); break;
    case SCR_TRANSLATE: PaintTranslate(dc, width, height); break;
    case SCR_CAMERA: PaintCamera(dc, width, height); break;
    case SCR_SHORTCUTS: PaintShortcuts(dc, width, height); break;
    case SCR_SETTINGS: PaintSettings(dc, width, height); break;
    default: PaintMusic(dc, width, height); break;
    }
}


void SwitchScreen(int to) {
    if (to < 0 || to >= kScreenCount) to = SCR_HOME;
    if (to == g_notch.screen && !g_notch.transitioning) return;
    // Entering Home from another screen always lands on the narrow song
    // view (the wide all-menus view is only via the menu cluster tab).
    if (to == SCR_HOME && g_notch.screen != SCR_HOME) g_notch.homeView = 0;
    if (g_notch.transitioning || g_notch.settings.perf >= 2) {
        g_notch.screen = to;
        g_notch.transitioning = false;
    } else {
        g_notch.transFrom = g_notch.screen;
        g_notch.screen = to;
        g_notch.transStart = GetTickCount64();
        g_notch.transitioning = true;
    }
    if (to != SCR_HOME) g_notch.homeEdit = false;
    if (to == SCR_WEATHER) StartWeatherFetchIfNeeded(false);
    if (to == SCR_VOLUME && !g_notch.volLoaded) RefreshVolumeSessions();
    // Panel height follows the screen (like the reference: short music
    // panel, tall home panel). Mid-flight is fine: the spring retargets
    // keeping its velocity.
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
        bool musicAmbient = g_notch.screen == SCR_MUSIC ||
                            (g_notch.screen == SCR_HOME && g_notch.homeView == 0) ||
                            (g_notch.transitioning &&
                             (g_notch.transFrom == SCR_MUSIC || g_notch.transFrom == SCR_HOME));
        if (musicAmbient && g_notch.music.hasTint && !g_notch.settings.light && g_notch.settings.perf < 2) {
            COLORREF topC = LerpColor(g_notch.music.tintTop, g_notch.cPillTop, 1.0 - f);
            topC = LerpColor(topC, RGB(0, 0, 0), 0.45);
            COLORREF botC = LerpColor(g_notch.music.tintBottom, g_notch.cPillBottom, 1.0 - f * 0.92);
            botC = LerpColor(botC, RGB(0, 0, 0), 0.6);
            Gdiplus::LinearGradientBrush gradient(
                Gdiplus::PointF(0.0f, 0.0f),
                Gdiplus::PointF(0.0f, static_cast<Gdiplus::REAL>(rc.bottom)), ToGdiColor(topC),
                ToGdiColor(botC));
            g.FillPath(&gradient, &path);
        } else if (musicAmbient && g_notch.music.hasTint && g_notch.settings.light && g_notch.settings.perf < 2) {
            COLORREF topC = LerpColor(g_notch.music.tintMid, g_notch.cPillTop, 0.88);
            COLORREF botC = LerpColor(g_notch.music.tintBottom, g_notch.cPillBottom, 0.82);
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
        bool musicAmbient = g_notch.screen == SCR_MUSIC ||
                            (g_notch.screen == SCR_HOME && g_notch.homeView == 0) ||
                            (g_notch.transitioning &&
                             (g_notch.transFrom == SCR_MUSIC || g_notch.transFrom == SCR_HOME));
        if (!musicAmbient || !g_notch.music.hasTint || g_notch.settings.light || g_notch.settings.perf >= 2 ||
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
    RECT glassCluster{S(18), S(3), S(18) + S(22) * 4 + S(5) * 3 + S(4), S(3) + S(22) + S(4)};
    bool hasGlass = g_notch.expanded && !g_notch.settings.light;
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
            static const int kScreens[4] = {SCR_HOME, SCR_CLIP, SCR_TIMER, 99};
            int btnW2 = S(22), btnH2 = S(22), gap2 = S(5);
            for (int i = 0; i < 4; ++i) {
                int bx = offsetX + S(18) + S(2) + i * (btnW2 + gap2);
                RECT btn{bx, S(5), bx + btnW2, S(5) + btnH2};
                bool act = false;
                if (i == 0) act = g_notch.screen == SCR_HOME && g_notch.homeView == 0;
                else if (i == 3) act = g_notch.screen == SCR_HOME && g_notch.homeView == 1;
                else act = g_notch.screen == kScreens[i];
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
        !g_notch.dragging && !g_notch.scrubbing && !g_notch.menuOpen && !g_inputHwnd &&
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
        g_notch.volDragKind = 0;
        g_notch.volDragIndex = -1;
        g_notch.dragging = false;
        g_notch.scrubbing = false;
        InvalidateRect(g_notch.hwnd, nullptr, FALSE);
    }

    if (g_notch.transitioning && now - g_notch.transStart >= 240) {
        g_notch.transitioning = false;
        RetargetToTarget();
    }

    {
        double target = (g_notch.expanded && g_notch.inside) ? 1.0 : 0.0;
        double diff = target - g_notch.dotsAlpha;
        if (diff != 0.0) {
            g_notch.dotsAlpha += diff * 0.18;
            if (std::abs(g_notch.dotsAlpha - target) < 0.01) g_notch.dotsAlpha = target;
        }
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
            if (g_notch.settings.wWeather) StartWeatherFetchIfNeeded(false);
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
            if (g_notch.settings.hideFullscreen && g_notch.hwnd && !g_notch.userHidden) {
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
                }
            }
        }
    }
    if (g_notch.userHidden || g_notch.fsHidden) return;

    bool still = g_notch.settings.perf == 3;
    bool needsPaint =
                      (g_notch.dotsAlpha > 0.001 && g_notch.dotsAlpha < 0.999) ||
                      (!still && g_notch.animating) || g_notch.transitioning ||
                      (g_notch.expanded && g_notch.music.hasSession && g_notch.music.playing) ||
                      (g_notch.expanded && g_notch.screen == SCR_TIMER &&
                       (SoonestTimerIndex() >= 0 || g_notch.swRunning || g_notch.focusRunning ||
                        g_notch.ringingAlarm >= 0)) ||
                      (g_notch.expanded && g_notch.screen == SCR_CAMERA && g_notch.camRunning) ||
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
    if (text.empty() && kind != IN_WEATHER_CITY && kind != IN_CLIP_SEARCH) return;
    switch (kind) {
    case IN_TASK:
        g_notch.tasks.push_back(TaskItem{false, text});
        g_notch.planScroll = static_cast<int>(g_notch.tasks.size());
        break;
    case IN_NOTE:
        g_notch.notes.push_back(text);
        break;
    case IN_EVENT: {
        size_t pos = 0, len = 0;
        int h = 0, m = 0;
        if (!FindClockToken(text, &pos, &h, &m, &len)) break;
        std::wstring lower = Lower(text);
        bool tomorrow = lower.find(L"tomorrow") != std::wstring::npos || lower.find(L"mañana") != std::wstring::npos;
        std::wstring title = Trim(text.substr(0, pos) + text.substr(pos + len));
        // strip the word tomorrow from the title
        {
            std::wstring t2;
            std::wstring low2 = Lower(title);
            size_t tp = low2.find(L"tomorrow");
            if (tp != std::wstring::npos) title = Trim(title.substr(0, tp) + title.substr(tp + 8));
        }
        if (title.empty()) title = L"Event";
        SYSTEMTIME now{};
        GetLocalTime(&now);
        SYSTEMTIME when = now;
        when.wHour = static_cast<WORD>(h);
        when.wMinute = static_cast<WORD>(m);
        when.wSecond = 0;
        when.wMilliseconds = 0;
        if (tomorrow || (h < now.wHour || (h == now.wHour && m <= now.wMinute))) {
            FILETIME ft{};
            SystemTimeToFileTime(&when, &ft);
            ULARGE_INTEGER v{};
            v.LowPart = ft.dwLowDateTime;
            v.HighPart = ft.dwHighDateTime;
            v.QuadPart += static_cast<ULONGLONG>(24ULL * 3600 * 10000000ULL);
            ft.dwLowDateTime = v.LowPart;
            ft.dwHighDateTime = v.HighPart;
            FileTimeToSystemTime(&ft, &when);
        }
        EventItem e;
        e.when = when;
        e.title = title;
        g_notch.events.push_back(std::move(e));
        std::sort(g_notch.events.begin(), g_notch.events.end(), [](const EventItem& a, const EventItem& b) {
            return SystemTimeToTicks(a.when) < SystemTimeToTicks(b.when);
        });
        break;
    }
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
    case IN_WEATHER_CITY:
        g_notch.settings.city = text; // empty = auto by IP
        g_notch.weatherTried = false;
        g_weatherOkOut = false;
        StartWeatherFetchIfNeeded(true);
        break;
    case IN_TRANSLATE:
        g_notch.transInput = text;
        if (!text.empty()) StartTranslateFetch(text);
        break;
    case IN_CLIP_SEARCH:
        g_notch.clipSearch = text;
        g_notch.clipScroll = 0;
        g_notch.clipPreview = -1;
        break;
    case IN_CLIP_TEXT:
        if (!text.empty()) {
            ClipItem c;
            c.kind = 0;
            c.text = text;
            c.extra = L"Text";
            c.tick = GetTickCount64();
            g_notch.clips.insert(g_notch.clips.begin(), std::move(c));
        }
        break;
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

void CaptureCameraPhoto() {
    Gdiplus::Bitmap* frame = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_camMutex);
        if (g_camSharedFrame) {
            frame = g_camSharedFrame->Clone(0, 0, g_camSharedFrame->GetWidth(),
                                            g_camSharedFrame->GetHeight(), PixelFormat32bppARGB);
        }
    }
    if (!frame) return;
    CLSID encoder{};
    if (GetEncoderClsid(L"image/png", &encoder) < 0) {
        delete frame;
        return;
    }
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t name[64]{};
    swprintf_s(name, L"\\cam_%04d%02d%02d_%02d%02d%02d.png", st.wYear, st.wMonth, st.wDay,
               st.wHour, st.wMinute, st.wSecond);
    std::wstring path = AppDataDir() + name;
    EnsureDir(AppDataDir());
    if (frame->Save(path.c_str(), &encoder) == Gdiplus::Ok) {
        g_notch.camError = L"Saved " + std::wstring(name);
        MessageBeep(MB_OK);
    }
    delete frame;
    if (g_notch.hwnd) InvalidateRect(g_notch.hwnd, nullptr, FALSE);
}

HomeWidgetCfg* FindHomeWidget(int id) {
    for (auto& w : g_notch.homeWidgets) {
        if (w.id == id) return &w;
    }
    return nullptr;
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
    if (g_notch.menuOpen && a.kind != A_MenuItem && a.kind != A_GearMenu) {
        g_notch.menuOpen = false;
    }
    switch (a.kind) {
    case A_NavHome:
        g_notch.homeView = 0;
        SwitchScreen(SCR_HOME);
        if (g_notch.expanded) RetargetToTarget();
        break;
    case A_NavMenu:
        SwitchScreen(SCR_HOME);
        g_notch.homeView = 1;
        if (g_notch.expanded) RetargetToTarget();
        break;
    case A_HomePage:
        g_notch.homePage = a.param;
        break;
    case A_HomePageStep:
        g_notch.homePage += a.param;
        break;
    case A_GearMenu:
        g_notch.menuOpen = !g_notch.menuOpen;
        break;
    case A_MenuItem:
        g_notch.menuOpen = false;
        if (a.param == 0) {
            SwitchScreen(SCR_SETTINGS);
        } else if (a.param == 1) {
            g_notch.userHidden = true;
            if (g_notch.hwnd) ShowWindow(g_notch.hwnd, SW_HIDE);
            return;
        } else if (a.param == 2) {
            if (g_notch.appWindow) PostMessageW(g_notch.appWindow, WM_DESTROY, 0, 0);
            return;
        }
        break;
    case A_HomeEditToggle:
        g_notch.homeEdit = !g_notch.homeEdit;
        if (g_notch.homeEdit) {
            g_notch.homePage = 0;
            SwitchScreen(SCR_HOME);
        }
        break;
    case A_WidgetHide:
        if (HomeWidgetCfg* w = FindHomeWidget(a.param)) {
            w->enabled = false;
            SaveNotchData();
        }
        break;
    case A_WidgetShow:
        if (HomeWidgetCfg* w = FindHomeWidget(a.param)) {
            w->enabled = true;
            SaveNotchData();
        }
        break;
    case A_WidgetSize:
        if (HomeWidgetCfg* w = FindHomeWidget(a.param)) {
            w->cols = w->cols == 1 ? 2 : 1;
            SaveNotchData();
        }
        break;
    case A_WidgetLeft:
    case A_WidgetRight: {
        int dir = a.kind == A_WidgetLeft ? -1 : 1;
        int idx = -1;
        for (int i = 0; i < static_cast<int>(g_notch.homeWidgets.size()); ++i) {
            if (g_notch.homeWidgets[static_cast<size_t>(i)].id == a.param) idx = i;
        }
        if (idx >= 0) {
            int j = idx + dir;
            while (j >= 0 && j < static_cast<int>(g_notch.homeWidgets.size()) &&
                   !g_notch.homeWidgets[static_cast<size_t>(j)].enabled) {
                j += dir;
            }
            if (j >= 0 && j < static_cast<int>(g_notch.homeWidgets.size())) {
                std::swap(g_notch.homeWidgets[static_cast<size_t>(idx)],
                          g_notch.homeWidgets[static_cast<size_t>(j)]);
                SaveNotchData();
            }
        }
        break;
    }
    case A_Tab:
        SwitchScreen(a.param);
        return;
    case A_HomeTile:
        SwitchScreen(a.param);
        return;
    case A_Prev: SendMediaCommand(0); return;
    case A_Play: SendMediaCommand(1); return;
    case A_Next: SendMediaCommand(2); return;
    case A_OpenMain:
        if (g_notch.appWindow) PostMessageW(g_notch.appWindow, WM_APP_SHOW, 0, 0);
        return;
    case A_FocusPreset:
        g_notch.focusWork = true;
        g_notch.focusRunning = false;
        g_notch.focusPausedMs = static_cast<ULONGLONG>(a.param) * 60000ULL;
        g_notch.focusDeadline = GetTickCount64() + g_notch.focusPausedMs;
        break;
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
    case A_CopyAgentPrompt:
        CopyTextToClipboard(L"curl -X POST http://127.0.0.1:47831/agent -H \"Content-Type: application/json\" -d \"{\\\"agent\\\":\\\"Claude Code\\\",\\\"status\\\":\\\"working\\\",\\\"title\\\":\\\"session\\\",\\\"message\\\":\\\"what you are doing\\\"}\"");
        g_notch.clipToastUntil = GetTickCount64() + 1500;
        return;
    case A_VolCaptureMute:
        if (g_notch.captureVol) {
            BOOL m = FALSE;
            g_notch.captureVol->GetMute(&m);
            g_notch.captureVol->SetMute(!m, nullptr);
        }
        break;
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
    case A_FileOpen: {
        if (a.param < 0 || a.param >= static_cast<int>(g_notch.fileTray.size())) return;
        ShellExecuteW(g_notch.hwnd, L"open", g_notch.fileTray[static_cast<size_t>(a.param)].c_str(),
                      nullptr, nullptr, SW_SHOWNORMAL);
        return;
    }
    case A_FileCopy: {
        if (a.param < 0 || a.param >= static_cast<int>(g_notch.fileTray.size())) return;
        std::wstring path = g_notch.fileTray[static_cast<size_t>(a.param)];
        std::wstring folder = path;
        size_t slash = folder.find_last_of(L"\\/");
        if (slash != std::wstring::npos) folder = folder.substr(0, slash);
        ShellExecuteW(g_notch.hwnd, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        return;
    }
    case A_FileDel:
        if (a.param >= 0 && a.param < static_cast<int>(g_notch.fileTray.size())) {
            g_notch.fileTray.erase(g_notch.fileTray.begin() + a.param);
            SaveNotchData();
        }
        break;
    case A_PlanTab:
        g_notch.planTab = a.param;
        g_notch.planScroll = 0;
        SwitchScreen(SCR_PLAN);
        break;
    case A_TaskAdd:
        ShowNotchInput(IN_TASK, L"New task", L"");
        return;
    case A_NoteAdd:
        ShowNotchInput(IN_NOTE, L"New note", L"");
        return;
    case A_EventAdd:
        ShowNotchInput(IN_EVENT, L"Like: 18:30 Dentist  or  tomorrow 9:00 Standup", L"");
        return;
    case A_TaskToggle:
        if (a.param >= 0 && a.param < static_cast<int>(g_notch.tasks.size())) {
            g_notch.tasks[static_cast<size_t>(a.param)].done =
                !g_notch.tasks[static_cast<size_t>(a.param)].done;
            SaveNotchData();
        }
        break;
    case A_TaskDel:
        if (a.param >= 0 && a.param < static_cast<int>(g_notch.tasks.size())) {
            g_notch.tasks.erase(g_notch.tasks.begin() + a.param);
            SaveNotchData();
        }
        break;
    case A_NoteCopy:
        if (a.param >= 0 && a.param < static_cast<int>(g_notch.notes.size()))
            CopyTextToClipboard(g_notch.notes[static_cast<size_t>(a.param)]);
        return;
    case A_NoteDel:
        if (a.param >= 0 && a.param < static_cast<int>(g_notch.notes.size())) {
            g_notch.notes.erase(g_notch.notes.begin() + a.param);
            SaveNotchData();
        }
        break;
    case A_EventDel:
        if (a.param >= 0 && a.param < static_cast<int>(g_notch.events.size())) {
            g_notch.events.erase(g_notch.events.begin() + a.param);
            SaveNotchData();
        }
        break;
    case A_WeatherRefresh:
        if (g_notch.screen == SCR_VOLUME) {
            RefreshVolumeSessions();
        } else {
            g_notch.weatherTried = false;
            StartWeatherFetchIfNeeded(true);
        }
        break;
    case A_WeatherCity:
        ShowNotchInput(IN_WEATHER_CITY, L"City name — leave empty for auto-detect by IP",
                       g_notch.settings.city.c_str());
        return;
    case A_VolMute:
        if (g_notch.masterVol) {
            BOOL m = FALSE;
            g_notch.masterVol->GetMute(&m);
            g_notch.masterVol->SetMute(!m, nullptr);
        }
        break;
    case A_VolSessionMute:
        if (a.param >= 0 && a.param < static_cast<int>(g_notch.volSessions.size())) {
            VolSession& vs = g_notch.volSessions[static_cast<size_t>(a.param)];
            vs.volume->SetMute(!vs.muted, nullptr);
            vs.muted = !vs.muted;
        }
        break;
    case A_AgentClear:
        g_notch.agents.clear();
        g_notch.agentScroll = 0;
        break;
    case A_AgentOpen:
        break;
    case A_TransInput:
        ShowNotchInput(IN_TRANSLATE, L"English text to translate", g_notch.transInput.c_str());
        return;
    case A_TransLang:
        g_notch.transLang = (g_notch.transLang + 1) % kTransCount;
        if (!g_notch.transInput.empty()) StartTranslateFetch(g_notch.transInput);
        break;
    case A_TransCopy:
        CopyTextToClipboard(g_notch.transOutput);
        return;
    case A_CamToggle:
        if (g_notch.camRunning) StopCamera();
        else StartCamera();
        break;
    case A_CamCapture:
        CaptureCameraPhoto();
        return;
    case A_SetCycle:
        if (a.param == 0) {
            g_notch.settings.light = !g_notch.settings.light;
            ApplyPalette();
            SaveNotchData();
        } else if (a.param == 1) {
            g_notch.settings.perf = (g_notch.settings.perf + 1) % 4;
            ApplyPerfTimer();
            SaveNotchData();
        } else if (a.param == 2) {
            g_notch.settings.lang = (g_notch.settings.lang + 1) % kLangCount;
            SaveNotchData();
        } else if (a.param == 9) {
            g_notch.posFrac = 0.5;
            PositionNotch(g_notch.curW, g_notch.curH);
            if (g_notch.appWindow) PostMessageW(g_notch.appWindow, WM_APP_NOTCHMOVED, 500, 0);
            return;
        }
        break;
    case A_SetToggle:
        if (a.param == 3) g_notch.settings.hideFullscreen = !g_notch.settings.hideFullscreen;
        else if (a.param == 4) g_notch.settings.wClock = !g_notch.settings.wClock;
        else if (a.param == 5) g_notch.settings.wWeather = !g_notch.settings.wWeather;
        else if (a.param == 6) g_notch.settings.wEvent = !g_notch.settings.wEvent;
        else if (a.param == 7) g_notch.settings.wMusic = !g_notch.settings.wMusic;
        SaveNotchData();
        break;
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
        ApplyPalette();
        g_notch.bigTime = MakeLocalFont(hwnd, L"Calibri", 24, FW_SEMIBOLD);
        g_notch.serif = MakeLocalFont(hwnd, L"Calibri", 15, FW_NORMAL);
        g_notch.serifBig = MakeLocalFont(hwnd, L"Calibri", 26, FW_NORMAL);
        g_notch.serifSmall = MakeLocalFont(hwnd, L"Calibri", 11, FW_NORMAL);
        g_notch.calmBody = MakeLocalFont(hwnd, L"Calibri", 11, FW_NORMAL);
        g_notch.calmBodyBold = MakeLocalFont(hwnd, L"Calibri", 11, FW_SEMIBOLD);
        g_notch.calmMeta = MakeLocalFont(hwnd, L"Calibri", 10, FW_NORMAL);
        g_notch.calmMetaBold = MakeLocalFont(hwnd, L"Calibri", 10, FW_SEMIBOLD);
        g_notch.calmWord = MakeLocalFont(hwnd, L"Calibri", 12, FW_SEMIBOLD);
        SizeWH size = CollapsedSize();
        g_notch.curW = size.w;
        g_notch.curH = size.h;
        g_notch.toW = size.w;
        g_notch.toH = size.h;
        timeBeginPeriod(1);
        SetTimer(hwnd, kAnimTimer, 10, nullptr);
        ApplyPerfTimer();
        SetTimer(hwnd, kPollTimer, 1000, nullptr);
        AddClipboardFormatListener(hwnd);
        DragAcceptFiles(hwnd, TRUE);
        StartAgentsServer();
        StartWeatherFetchIfNeeded(false);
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
        if (g_notch.volDragKind != 0 && g_notch.pressActive) {
            int px = point.x;
            if (g_notch.dibW > 0) px -= (g_notch.dibW - static_cast<int>(std::lround(g_notch.curW))) / 2;
            RECT tr{};
            bool found = false;
            for (auto& a : g_notch.actions) {
                if ((g_notch.volDragKind == 1 && a.kind == A_VolMaster) ||
                    (g_notch.volDragKind == 3 && a.kind == A_VolCapture) ||
                    (g_notch.volDragKind == 4 && a.kind == A_ClipScrollTrack) ||
                    (g_notch.volDragKind == 2 && a.kind == A_VolSession && a.param == g_notch.volDragIndex)) {
                    tr = a.rect;
                    found = true;
                    break;
                }
            }
            if (found && g_notch.volDragKind == 4) {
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
                return 0;
            }
            if (found && tr.right > tr.left) {
                double frac = static_cast<double>(px - tr.left) / static_cast<double>(tr.right - tr.left);
                if (frac < 0.0) frac = 0.0;
                if (frac > 1.0) frac = 1.0;
                float level = static_cast<float>(frac);
                if (g_notch.volDragKind == 1 && g_notch.masterVol) {
                    g_notch.masterVol->SetMasterVolumeLevelScalar(level, nullptr);
                } else if (g_notch.volDragKind == 3 && g_notch.captureVol) {
                    g_notch.captureVol->SetMasterVolumeLevelScalar(level, nullptr);
                } else if (g_notch.volDragKind == 2 && g_notch.volDragIndex >= 0 &&
                           g_notch.volDragIndex < static_cast<int>(g_notch.volSessions.size())) {
                    VolSession& vs = g_notch.volSessions[static_cast<size_t>(g_notch.volDragIndex)];
                    vs.volume->SetMasterVolume(level, nullptr);
                    vs.level = level;
                }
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
        // Clicking outside the inline editor commits it first (search pill
        // itself and its clear button keep the editing session alive).
        if (g_notch.clipEditSearch || g_notch.clipEditAdd) {
            int paIdx = HitTestActionIndex(point);
            int pk = (paIdx >= 0 && paIdx < static_cast<int>(g_notch.actions.size()))
                         ? g_notch.actions[static_cast<size_t>(paIdx)].kind
                         : -1;
            if (pk != A_ClipSearch && pk != A_ClipSearchClear) EndClipEdit(true);
        }
        g_notch.pressActive = true;
        g_notch.dragging = false;
        g_notch.pressHit = HitTest(point);
        g_notch.pressAction = HitTestActionIndex(point);
        if (g_notch.pressAction >= 0 && g_notch.pressAction < static_cast<int>(g_notch.actions.size())) {
            ActionRect& pa = g_notch.actions[static_cast<size_t>(g_notch.pressAction)];
            if (pa.kind == A_VolMaster) {
                g_notch.volDragKind = 1;
            } else if (pa.kind == A_VolCapture) {
                g_notch.volDragKind = 3;
            } else if (pa.kind == A_VolSession) {
                g_notch.volDragKind = 2;
                g_notch.volDragIndex = pa.param;
            } else if (pa.kind == A_ClipScrollTrack) {
                g_notch.volDragKind = 4;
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
            } else if (g_notch.volDragKind != 0) {
                // volume drag finished; level already applied on move/down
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
            g_notch.volDragKind = 0;
            g_notch.volDragIndex = -1;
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
        switch (g_notch.screen) {
        case SCR_HOME: g_notch.homePage += dir; break;
        case SCR_CLIP: g_notch.clipScroll += dir; break;
        case SCR_FILES: g_notch.fileScroll += dir; break;
        case SCR_PLAN: g_notch.planScroll += dir; break;
        case SCR_AGENTS: g_notch.agentScroll += dir; break;
        case SCR_VOLUME: g_notch.volScroll += dir; break;
        default: break;
        }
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

    case WM_DROPFILES: {
        HDROP drop = reinterpret_cast<HDROP>(wParam);
        UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
        for (UINT i = 0; i < count; ++i) {
            wchar_t buf[MAX_PATH * 2]{};
            if (DragQueryFileW(drop, i, buf, MAX_PATH * 2) > 0) {
                bool exists = std::find(g_notch.fileTray.begin(), g_notch.fileTray.end(),
                                        std::wstring(buf)) != g_notch.fileTray.end();
                if (!exists) g_notch.fileTray.push_back(buf);
            }
        }
        DragFinish(drop);
        SaveNotchData();
        SwitchScreen(SCR_FILES);
        Expand(false);
        g_notch.peekUntil = GetTickCount64() + 8000;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case kNotchData: {
        int code = static_cast<int>(wParam);
        if (code == 1 || code == 2) {
            AgentItem pending;
            bool has = false;
            {
                std::lock_guard<std::mutex> lock(g_agentMutex);
                if (g_hasPendingAgent) {
                    pending = g_pendingAgent;
                    g_hasPendingAgent = false;
                    has = true;
                }
            }
            if (has) {
                bool replaced = false;
                for (auto& a : g_notch.agents) {
                    if (a.agent == pending.agent && a.title == pending.title) {
                        a = pending;
                        replaced = true;
                        break;
                    }
                }
                if (!replaced) g_notch.agents.insert(g_notch.agents.begin(), std::move(pending));
            }
            if (code == 2) {
                SwitchScreen(SCR_AGENTS);
                Expand(false);
                g_notch.peekUntil = GetTickCount64() + 8000;
                MessageBeep(MB_OK);
            }
        } else if (code == 4) {
            std::lock_guard<std::mutex> lock(g_weatherMutex);
            g_notch.weatherCity = g_weatherCityOut;
            g_notch.weatherTemp = g_weatherTempOut;
            g_notch.weatherWind = g_weatherWindOut;
            g_notch.weatherCode = g_weatherCodeOut;
            g_notch.weatherDay = g_weatherDayOut;
            g_notch.weatherSummary = g_weatherSummaryOut;
            g_notch.weatherLoading = false;
            g_notch.weatherTried = true;
            g_notch.weatherAt = GetTickCount64();
        } else if (code == 5) {
            std::lock_guard<std::mutex> lock(g_transMutex);
            g_notch.transOutput = g_transOut;
            g_notch.transLoading = false;
        } else if (code == 6) {
            std::lock_guard<std::mutex> lock(g_camMutex);
            if (!g_camSharedError.empty()) g_notch.camError = g_camSharedError;
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        if (!g_notch.expanded) RetargetCollapsed();
        return 0;
    }

    case kNotchInputDone:
        HandleInputDone(static_cast<int>(wParam), g_inputText);
        return 0;

    case WM_APP_NOTCHLAUNCH: {
        g_notch.userHidden = false;
        g_notch.fsHidden = false;
        g_notch.homeView = 0;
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
        StopCamera();
        RemoveClipboardFormatListener(hwnd);
        DragAcceptFiles(hwnd, FALSE);
        if (g_notch.camFrame) {
            delete g_notch.camFrame;
            g_notch.camFrame = nullptr;
        }
        timeEndPeriod(1);
        if (g_notch.bigTime) {
            DeleteObject(g_notch.bigTime);
            g_notch.bigTime = nullptr;
        }
        if (g_notch.serif) {
            DeleteObject(g_notch.serif);
            g_notch.serif = nullptr;
        }
        if (g_notch.serifBig) {
            DeleteObject(g_notch.serifBig);
            g_notch.serifBig = nullptr;
        }
        if (g_notch.serifSmall) {
            DeleteObject(g_notch.serifSmall);
            g_notch.serifSmall = nullptr;
        }
        if (g_notch.calmBody) { DeleteObject(g_notch.calmBody); g_notch.calmBody = nullptr; }
        if (g_notch.calmBodyBold) { DeleteObject(g_notch.calmBodyBold); g_notch.calmBodyBold = nullptr; }
        if (g_notch.calmMeta) { DeleteObject(g_notch.calmMeta); g_notch.calmMeta = nullptr; }
        if (g_notch.calmMetaBold) { DeleteObject(g_notch.calmMetaBold); g_notch.calmMetaBold = nullptr; }
        if (g_notch.calmWord) { DeleteObject(g_notch.calmWord); g_notch.calmWord = nullptr; }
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
    // Startup state: collapsed compact pill resting on the narrow song
    // Home. Starting expanded on the wide Music screen left the island
    // stuck open (restCompact was off) until Home was clicked by hand.
    g_notch.screen = SCR_HOME;
    g_notch.homeView = 0;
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
