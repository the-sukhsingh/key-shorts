#pragma once

#include "common.h"

// Dynamic-Island-style pill pinned to the bottom-center of the primary monitor,
// independent of the main window (which may be hidden in the tray).
// Compact until the cursor comes near it; then it springs open to one of
// three screens: Home (music), Clipboard history, and Timer.
HWND CreateDesktopNotch(HWND mainWindow, HINSTANCE instance, int initialPermille);
void LayoutNotch(HWND notch);
void DestroyNotch(HWND notch);
