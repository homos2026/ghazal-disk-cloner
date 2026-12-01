#pragma once
#ifdef _WIN32
#include <windows.h>

namespace ghazal {

/// Runs the GHAZAL AUTO Disk Cloner Pro Dark Win32 GUI message loop.
int run_main_window(HINSTANCE hInst, int nCmdShow);

}  // namespace ghazal
#endif
