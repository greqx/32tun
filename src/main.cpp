// Copyright (c) 2026 Greg

#include <windows.h>

#include <commctrl.h>

#include "ui.h"

// comctl32 v6 (declared in the manifest) is what gives the ListView and buttons
// the modern look; the classes must be registered before any control is created.
int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCmd) {
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);
    return RunUi(instance, showCmd);
}
