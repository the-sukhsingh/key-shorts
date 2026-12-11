# KeyShorts

A tiny native Windows utility for global keyboard shortcuts, per-app shortcuts, key remaps, and key-sequence macros. Single small C++ executable, no installer, no runtime dependencies, starts with Windows, and lives in the tray.

Built with pure Win32 and a low-level keyboard hook so it stays out of the way: no Electron, no .NET, no background services.

## Features

- **Global shortcuts** that can launch a program, run a command, or type a key sequence.
- **Reuse open windows** - a launch rule can bring up the app's existing windows and cycle through them on each press instead of starting a new instance.
- **Per-app scopes** - a rule can apply everywhere or only while a specific `exe` is focused.
- **Key remapping** - turn any key into any other key or key combination (hold-through, so modifiers work).
- **Macros** - send text and special keys with `{WAIT}`, `{CTRL DOWN}`, and similar tokens.
- **Repeat while held** for macro rules.
- **Notch** - a Dynamic Island-style pill on the primary display, always on the desktop even when the main window is in the tray. Redesigned as a modular island with a tab bar (tooltips on hover) and a Home launcher with widget cards (clock, weather, next event, now playing). Tabs, all data stored locally in `%APPDATA%\KeyShorts\notch_data.txt`:
  - **Music** - media session with artwork-tinted gradient, seekable progress, transport controls, and live synced lyrics (free LRCLIB lookup).
  - **Timer** - multiple countdowns (presets + custom), stopwatch, Pomodoro focus/break cycles, and daily alarms with snooze/dismiss.
  - **Clipboard** - text, image, and file-copy history (latest first, pinned items survive Clear); click to copy again.
  - **Files** - drop files on the island to park them in a tray; open the file or its folder later.
  - **Plan** - tasks (tick off), notes (click to copy), and events in plain words ("18:30 Dentist", "tomorrow 9:00 Standup").
  - **Weather** - current conditions via Open-Meteo (free, no key), auto-located by IP or set your own city.
  - **Volume** - WASAPI mixer: master volume/mute plus per-app session sliders.
  - **Agents** - coding-agent status over a local HTTP server (see below); "waiting" auto-opens the island.
  - **Translate** - English to 11 languages (free MyMemory), tap the language to cycle.
  - **Camera** - Media Foundation preview that stays on your PC; Capture saves a PNG to the KeyShorts AppData folder.
  - **Shortcuts** - island hotkeys and gestures. **Settings** - dark/light theme, four performance levels (Best/Balanced/Light/Still), 12 UI languages, fullscreen-hide, and compact-pill widgets (clock/weather/next event/music).

  Compact resting pill shows a live-activity priority (agent waiting > alarm > timer done > playing music > soonest timer > focus/stopwatch > next event > clock/weather). Click to toggle compact-rest, proximity expands on hover-dwell, wheel over the tab bar flips screens, wheel over a list scrolls it. Drag along the top edge to reposition (double-click or tray "Center notch" resets); position saves in `notch_position`. Hotkeys: **Alt+Space** opens the island launcher, **Ctrl+Alt+Shift+I** hides/shows it (also in the tray menu). The island hides automatically over fullscreen games/films (Settings toggle).

  Coding agents can post status to the island's local server (127.0.0.1 only, nothing leaves the PC):

  ```powershell
  curl -X POST http://127.0.0.1:47831/agent -H "Content-Type: application/json" -d "{\"agent\":\"Claude Code\",\"status\":\"waiting\",\"title\":\"session\",\"message\":\"Allow npm test?\"}"
  ```

  `status` is `working`, `waiting`, `done`, or `error`; `waiting`/permission statuses auto-expand the island and pin it briefly.
- **Master enable switch**, **run at startup**, and **tray** operation.
- **Human-editable config** at `%APPDATA%\KeyShorts\config.ini`.
- **Tiny footprint**: native Win32, single-digit MB private memory, no runtime.

## Build

Requirements: Visual Studio 2022 with the C++ tools (or CMake 3.20+ with any MSVC/MinGW toolchain).

```powershell
.\build.ps1
```

Output: `build\Release\KeyShorts.exe`.

Manual build:

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```

## Usage

1. Run `KeyShorts.exe`. It opens the rule manager and stays in the tray when closed.
2. Press **+ Add rule**, then **Set...** next to Trigger and press the key combination you want.
3. Choose an action:
   - **Launch program** - target is an exe or a URL (opened with `ShellExecute`). Tick **Reuse open windows (cycle)** to focus the app's existing windows and cycle through them instead of opening a new one.
   - **Run command** - target is passed to `cmd.exe /c`.
   - **Send keys** - a macro such as `Hello{ENTER}` or `{CTRL}c`.
   - **Remap key** - target is a key or combo such as `Esc` or `Ctrl+C`.
4. Pick a scope: **Global** or **Only in app** with an executable name like `chrome.exe`.
5. Changes save immediately and apply instantly.

Close the window to hide it to the tray. Right-click the tray icon for enable/disable, startup, config, and exit.

## Trigger and remap syntax

Triggers and remap targets use names joined by `+`:

```
Ctrl+Alt+T      Ctrl+Shift+Esc      Win+Space
CapsLock        F13                 LCtrl (modifier only)
Ctrl+Alt+Left   RCtrl+`            VK_A4
```

Modifier names: `Ctrl`, `Shift`, `Alt`, `Win`, plus left/right variants (`LCtrl`, `RCtrl`, `LShift`, `RShift`, `LAlt`, `RAlt`, `LWin`, `RWin`).

## Macro syntax

| Token | Meaning |
|---|---|
| plain text | typed as Unicode (layout-independent) |
| `{CTRL}`, `{SHIFT}`, `{ALT}`, `{WIN}` | apply to the next key |
| `{CTRL DOWN}` / `{CTRL UP}` | hold/release a modifier |
| `{ENTER}`, `{TAB}`, `{ESC}`, `{SPACE}`, `{BACKSPACE}` | named keys |
| `{F1}`..`{F24}`, `{UP}`, `{DOWN}`, `{PGUP}`, `{DELETE}` | named keys |
| `{WAIT 500}` | pause 500 ms |
| `{{` | literal `{` |

Example: `{CTRL}{SHIFT}{ESC}` opens Task Manager. `{WIN}r` opens Run. `Hi{ENTER}` types a message and sends it.

## Config

```ini
version=1
enabled=1
run_at_startup=1

[rule]
name=Open terminal
enabled=1
trigger=Ctrl+Alt+T
type=launch
target=wt.exe
args=
scope=global
app=
swallow=1
repeat=0
focus_existing=0
```

`type` is one of `launch`, `command`, `sendkeys`, `remap`. Scoped rules always win over global rules with the same trigger.

`focus_existing=1` (launch only) makes the shortcut reuse the program's open windows: the first press brings up the most recent one, further presses cycle through the rest, and a new instance is only started when none are open. Windows are matched by the executable's file name, so give the full path to the exe (or a path that resolves to it).

`launch` and `command` rules start in the active File Explorer folder, falling back to your home folder when no folder is open.

## Limits

- Windows hooks cannot see keys while an elevated (admin) window is focused unless KeyShorts also runs elevated.
- `Ctrl+Alt+Del`, `Win+L`, and other secure/reserved sequences cannot be intercepted.
- Some anti-cheat protected games block synthetic input.
- A low-level hook is powerful; some antivirus tools may warn about it.

## Memory

KeyShorts is a native Win32 app. Measure it yourself:

```powershell
.\tools\measure-memory.ps1
```
