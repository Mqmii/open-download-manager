#include "ODMApp.h"

#include <cstring>

#if defined(_WIN32)
  #define WIN32_LEAN_AND_MEAN
  #define NOMINMAX
  #include <windows.h>
  #include <ole2.h>
  #pragma comment(lib, "ole32.lib")
#endif

int main(int argc, char* argv[]) {
    bool start_minimized = false;
    for (int i = 1; i < argc; ++i) {
        if (argv[i] && _stricmp(argv[i], "--minimized") == 0) {
            start_minimized = true;
            break;
        }
    }

#if defined(_WIN32)
    // Single instance: the bridge server owns 127.0.0.1:47923, so a second
    // copy must not run — hand-offs always reach the one running instance.
    HANDLE inst_mtx =
        CreateMutexW(nullptr, TRUE, L"Local\\ODM.SingleInstance.Bridge");
    if (inst_mtx && GetLastError() == ERROR_ALREADY_EXISTS) {
        // Silent exit when launched automatically at Windows login.
        if (!start_minimized) {
            MessageBoxW(nullptr,
                        L"ODM is already running. Check the taskbar or System tray.",
                        L"ODM", MB_OK | MB_ICONINFORMATION);
        }
        CloseHandle(inst_mtx);
        return 0;
    }
#endif

#if defined(_WIN32)
    // OLE must be initialized on the UI thread for native drag-out (SHDoDragDrop)
    // and modern Shell dialogs; scoped outside ODMApp so it outlives Ultralight.
    const bool ole_ok = SUCCEEDED(OleInitialize(nullptr));
#endif

    {
        odm::ODMApp app(start_minimized);
        app.Run();
    }

#if defined(_WIN32)
    if (ole_ok) OleUninitialize();
    if (inst_mtx) CloseHandle(inst_mtx);
#endif
    return 0;
}
