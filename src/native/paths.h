// Project root (set from the DLL's own location) and paths below it.
// Shared by the chain and modes DLLs.
#pragma once
#include <windows.h>

static wchar_t g_root[MAX_PATH] = {0};

// out = g_root + "\" + relative, or "" if the root is unknown or it would not fit.
static void RootPath(wchar_t* out, size_t count, const wchar_t* relative) {
    if (!count) return;
    out[0] = 0;
    if (!g_root[0] || !relative[0]) return;
    if (lstrlenW(g_root) + lstrlenW(relative) + 2 > (int)count) return;
    lstrcpyW(out, g_root);
    lstrcatW(out, L"\\");
    lstrcatW(out, relative);
}
