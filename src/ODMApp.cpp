#if defined(_WIN32)
  #define WIN32_LEAN_AND_MEAN
  #define NOMINMAX
#endif

#include "ODMApp.h"

#include "Checksum.h"
#include "VirusScan.h"
#include "UpdateCheck.h"
#include "MpdParser.h"
#include "YtDlp.h"

#include <Ultralight/ConsoleMessage.h>
#include <Ultralight/MouseEvent.h>
#include <Ultralight/View.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <curl/curl.h>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <thread>
#include <vector>

// MediaInfoDLL: the vcpkg-built mediainfo.dll exports the plain C API only
// (the C++ MediaInfoLib::MediaInfo class is not exported), so we use the
// official wrapper that binds the same class interface to those C exports.
// _UNICODE makes the wrapper select the wide (W) variants, matching the
// UTF-16 paths we pass on Windows; it deliberately does NOT define UNICODE,
// so windows.h A/W macro resolution elsewhere is unaffected.
#ifndef _UNICODE
  #define _UNICODE
#endif
#include "MediaInfoDLL/MediaInfoDLL_Static.h"

#if defined(_WIN32)
  #include <windows.h>
  #include <windowsx.h>   // GET_X_LPARAM / GET_Y_LPARAM
  #include <ole2.h>       // IDataObject / DROPEFFECT_*
  #include <shellapi.h>
  #include <commdlg.h>
  #include <shlobj.h>      // SHGetKnownFolderPath / SHDoDragDrop
  #include <shobjidl.h>    // IShellItemArray / IShellItemImageFactory / IDragSourceHelper2
  #include <knownfolders.h> // FOLDERID_Downloads
  #include <dwmapi.h>       // DwmSetWindowAttribute
  #include <mmsystem.h>     // PlaySoundW
  #include <timeapi.h>      // timeBeginPeriod / timeEndPeriod
  #pragma comment(lib, "ole32.lib")
  #pragma comment(lib, "comdlg32.lib")
  #pragma comment(lib, "shell32.lib")
  #pragma comment(lib, "dwmapi.lib")
  #pragma comment(lib, "winmm.lib")
  #endif

namespace odm {

namespace fs = std::filesystem;
//make bytes human readable.
static std::string HumanSize(double bytes) {
    const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    int u = 0;
    while (bytes >= 1024.0 && u < 4) { bytes /= 1024.0; ++u; }
    std::ostringstream os;
    os << std::fixed << std::setprecision(2) << bytes << " " << units[u];
    return os.str();
}

// Escape a value for embedding in the single-quoted JS string literals PostJS
// builds. Beyond the obvious quotes, U+2028 and U+2029 matter: engines older
// than ES2019 treat them as literal line terminators *inside* a string, so a
// video title or error message carrying one would truncate the statement and
// make the whole UI.onXxx(...) call vanish without a trace.
static std::string EscapeJS(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (size_t i = 0; i < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        // UTF-8 encodings of U+2028 (E2 80 A8) and U+2029 (E2 80 A9).
        if (c == 0xE2 && i + 2 < s.size() &&
            static_cast<unsigned char>(s[i + 1]) == 0x80 &&
            (static_cast<unsigned char>(s[i + 2]) == 0xA8 ||
             static_cast<unsigned char>(s[i + 2]) == 0xA9)) {
            out += static_cast<unsigned char>(s[i + 2]) == 0xA8 ? "\\u2028"
                                                                : "\\u2029";
            i += 2;
            continue;
        }
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '\'': out += "\\'";  break;
            case '"':  out += "\\\""; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:   out += static_cast<char>(c);
        }
    }
    return out;
}

// Convert ultralight::JSString (from JSValue::ToString()) to std::string.
static std::string ToStdStr(ultralight::JSString js) {
    ultralight::String s = js;          // JSString -> ultralight::String
    const char* utf8 = s.utf8().data();
    return utf8 ? std::string(utf8) : std::string(); // guard against nullptr (UB)
}

#if defined(_WIN32)
// UTF-8 <-> UTF-16 helpers so native dialogs handle non-ASCII paths
// (e.g. localized Windows folder names) without mojibake.
static std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return std::wstring();
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    if (len <= 0) return std::wstring();
    std::wstring w(static_cast<size_t>(len - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), len);
    return w;
}

static std::string WideToUtf8(const wchar_t* w) {
    if (!w) return std::string();
    int len = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 0) return std::string();
    std::string s(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), len, nullptr, nullptr);
    return s;
}
#endif

// Native save-file dialog. Returns empty string if cancelled.
static std::string NativeSaveDialog(const std::string& suggested_name) {
#if defined(_WIN32)
    std::wstring wname = Utf8ToWide(suggested_name);
    if (wname.size() >= MAX_PATH) wname.resize(MAX_PATH - 1);
    wchar_t buf[MAX_PATH] = {0};
    for (size_t i = 0; i < wname.size(); ++i) buf[i] = wname[i];

    OPENFILENAMEW ofn = {0};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner   = nullptr;
    ofn.lpstrFile   = buf;
    ofn.nMaxFile    = MAX_PATH;
    ofn.lpstrTitle  = L"Save downloaded file as";
    ofn.lpstrFilter = L"All Files\0*.*\0";
    ofn.nFilterIndex = 1;
    ofn.Flags       = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;

    if (GetSaveFileNameW(&ofn)) return WideToUtf8(buf);
    return std::string();
#else
    (void)suggested_name;
    return std::string();
#endif
}

// Return the user's OS Downloads folder, or "" on failure. Cached after the
// first lookup so periodic callers (like JS_GetDiskSpace) do not hit the Shell
// known-folder API and COM allocator on every poll.
static std::string GetDownloadsFolder() {
    static const std::string cached = []() -> std::string {
#if defined(_WIN32)
        PWSTR path = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, 0, nullptr, &path))) {
            std::wstring ws(path);
            CoTaskMemFree(path);
            int len = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1,
                                          nullptr, 0, nullptr, nullptr);
            if (len > 0) {
                std::string out(static_cast<size_t>(len) - 1, '\0');
                WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1,
                                    out.data(), len, nullptr, nullptr);
                return out;
            }
        }
        return "";
#else
        const char* home = std::getenv("HOME");
        if (!home) return "";
        fs::path p = fs::path(home) / "Downloads";
        if (fs::is_directory(p)) return p.string();
        return "";
#endif
    }();
    return cached;
}

#if defined(_WIN32)
// --- System tray (minimize-to-tray) ---------------------------------------
// Pressing the title-bar (X) hides the window to the notification area instead
// of quitting. The tray icon is owned by a *dedicated thread* with its own
// message loop: AppCore's internal run loop does not reliably dispatch
// WM_APP-range callback messages to the main window, so a click on a tray icon
// hosted by the main window would never be delivered. A separate hidden window
// on its own thread guarantees the tray notifications are handled.
//
// Left-clicking the tray icon restores the main window; right-clicking shows a
// menu whose "Quit" item performs the real shutdown.
//
// Two rules keep the tray glitch-free:
//  1. The WM_ODM_TRAY notification handler returns immediately — all real
//     work (window creation, SetForegroundWindow) is deferred through
//     WM_ODM_TRAY_OPEN / WM_ODM_TRAY_MENU so the shell is never kept waiting
//     (otherwise Windows paints the "not responding" busy cursor over the
//     tray icon).
//  2. The popup menu is a normally-activated topmost window dismissed via
//     WM_ACTIVATE(WA_INACTIVE), like a real menu — no mouse capture, so the
//     first click on an item always registers.
static const UINT   WM_ODM_TRAY      = WM_APP + 1;
// Deferred work messages, posted by the WM_ODM_TRAY handler to itself so the
// shell's notification callback returns immediately (see TrayWndProc).
static const UINT   WM_ODM_TRAY_OPEN   = WM_APP + 2;  // restore the main window
static const UINT   WM_ODM_TRAY_MENU   = WM_APP + 3;  // show the context menu
static const UINT   WM_ODM_TRAY_NOTIFY = WM_APP + 4;  // show a Windows toast notification
static const UINT   ID_TRAY_OPEN  = 1001;
static const UINT   ID_TRAY_QUIT  = 1002;
static const UINT   ODM_TRAY_UID  = 1;
static const UINT   ID_TRAY_SEP   = 1003;   // owner-draw separator id

struct TrayNotifyPayload {
    std::wstring title;
    std::wstring body;
};

// Fallbacks for older SDK headers (NOTIFYICON_VERSION_4 event codes).
#ifndef NIN_SELECT
  #define NIN_SELECT    (WM_USER + 0)
#endif
#ifndef NIN_KEYSELECT
  #define NIN_KEYSELECT (WM_USER + 1)
#endif
#ifndef NIN_BALLOONUSERCLICK
  #define NIN_BALLOONUSERCLICK (WM_USER + 5)
#endif
#ifndef NOTIFYICON_VERSION_4
  #define NOTIFYICON_VERSION_4 4
#endif

static WNDPROC g_orig_wndproc = nullptr;  // Ultralight's original window proc
static HWND    g_main_hwnd    = nullptr;  // the Ultralight main window
static HWND    g_tray_wnd     = nullptr;  // hidden window owned by tray thread
static HWND    g_menu_wnd     = nullptr;  // active dark-menu popup (tray thread)
static DWORD   g_tray_tid     = 0;        // tray thread id (for WM_QUIT)
static std::atomic<bool> g_tray_added{false};
static std::atomic<bool> g_real_quit{false};    // set when the user chooses "Quit"

// Load the embedded application icon (resource ID 1 in app.rc) at an exact
// pixel size. Prefers Comctl32's LoadIconWithScaleDown (WIC high-quality
// interpolation when a custom DPI sits between embedded frames) and falls back
// to LoadImageW (which picks the matching frame from our 14-frame .ico).
static HICON LoadAppIconAtSize(int px) {
    if (px <= 0) px = 16;
    HMODULE hMod = GetModuleHandleW(nullptr);
    using LoadIconWithScaleDownFn =
        HRESULT (WINAPI*)(HINSTANCE, PCWSTR, int, int, HICON*);
    static LoadIconWithScaleDownFn pLoadIconWithScaleDown = []() {
        HMODULE hComCtl = LoadLibraryW(L"comctl32.dll");
        return hComCtl ? reinterpret_cast<LoadIconWithScaleDownFn>(
                             GetProcAddress(hComCtl, "LoadIconWithScaleDown"))
                       : nullptr;
    }();
    HICON hIcon = nullptr;
    if (pLoadIconWithScaleDown &&
        SUCCEEDED(pLoadIconWithScaleDown(hMod, MAKEINTRESOURCEW(1), px, px, &hIcon)) &&
        hIcon) {
        return hIcon;
    }
    return reinterpret_cast<HICON>(LoadImageW(
        hMod, MAKEINTRESOURCEW(1), IMAGE_ICON, px, px, LR_DEFAULTCOLOR));
}

static HICON   g_icon_small   = nullptr;
static HICON   g_icon_big     = nullptr;

static void ApplyWindowIconsForDpi(HWND hwnd, UINT dpi) {
    if (!hwnd) return;
    if (!dpi) {
        if (UINT wDpi = GetDpiForWindow(hwnd)) dpi = wDpi;
        else dpi = 96;
    }
    int smallPx = GetSystemMetricsForDpi(SM_CXSMICON, dpi);
    int bigPx   = GetSystemMetricsForDpi(SM_CXICON, dpi);
    if (smallPx <= 0) smallPx = GetSystemMetrics(SM_CXSMICON);
    if (bigPx   <= 0) bigPx   = GetSystemMetrics(SM_CXICON);

    HICON hIconSmall = LoadAppIconAtSize(smallPx);
    HICON hIconBig   = LoadAppIconAtSize(bigPx);
    if (hIconSmall) {
        SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(hIconSmall));
        SetClassLongPtrW(hwnd, GCLP_HICONSM, reinterpret_cast<LONG_PTR>(hIconSmall));
        if (g_icon_small && g_icon_small != hIconSmall) DestroyIcon(g_icon_small);
        g_icon_small = hIconSmall;
    }
    if (hIconBig) {
        SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(hIconBig));
        SetClassLongPtrW(hwnd, GCLP_HICON, reinterpret_cast<LONG_PTR>(hIconBig));
        if (g_icon_big && g_icon_big != hIconBig) DestroyIcon(g_icon_big);
        g_icon_big = hIconBig;
    }
}

static void AddTrayIcon(HWND owner) {
    if (g_tray_added) return;

    // Load the tray icon directly at the system/taskbar small-icon metric for
    // this Per-Monitor-Aware thread so Explorer never bitmap-stretches a 16px
    // icon onto a 125%/150% DPI notification area.
    UINT trayDpi = 96;
    using GetDpiForSystemFn = UINT (WINAPI*)();
    static GetDpiForSystemFn pGetDpiForSystem =
        reinterpret_cast<GetDpiForSystemFn>(GetProcAddress(
            GetModuleHandleW(L"user32.dll"), "GetDpiForSystem"));
    if (pGetDpiForSystem) {
        if (UINT d = pGetDpiForSystem()) trayDpi = d;
    }
    int trayPx = GetSystemMetricsForDpi(SM_CXSMICON, trayDpi);
    if (trayPx <= 0) trayPx = GetSystemMetrics(SM_CXSMICON);

    HICON owned_icon = LoadAppIconAtSize(trayPx);
    HICON icon = owned_icon;
    if (!icon) {
        DWORD_PTR iconRes = 0;
        if (SendMessageTimeoutW(g_main_hwnd, WM_GETICON, ICON_SMALL, 0,
                                SMTO_ABORTIFHUNG, 150, &iconRes) && iconRes)
            icon = reinterpret_cast<HICON>(iconRes);
    }
    if (!icon)
        icon = reinterpret_cast<HICON>(GetClassLongPtrW(g_main_hwnd, GCLP_HICONSM));
    if (!icon)
        icon = LoadIconW(nullptr, reinterpret_cast<LPCWSTR>(IDI_APPLICATION));

    NOTIFYICONDATAW nid = {0};
    nid.cbSize           = sizeof(nid);
    nid.hWnd             = owner;
    nid.uID              = ODM_TRAY_UID;
    nid.uFlags           = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = WM_ODM_TRAY;
    nid.hIcon            = icon;
    wcscpy_s(nid.szTip, L"ODM - Open Download Manager");

    if (Shell_NotifyIconW(NIM_ADD, &nid)) {
        g_tray_added = true;
        nid.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &nid);
    }
    if (owned_icon) DestroyIcon(owned_icon);
}

static void RemoveTrayIcon(HWND owner) {
    if (!g_tray_added) return;
    NOTIFYICONDATAW nid = {0};
    nid.cbSize = sizeof(nid);
    nid.hWnd   = owner;
    nid.uID    = ODM_TRAY_UID;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    g_tray_added = false;
}

// Bring the main window back from the tray. Called on the tray thread, so we
// use the async variants and best-effort foreground activation.
static void ShowMainWindowFromTray() {
    if (!g_main_hwnd) return;
    if (IsIconic(g_main_hwnd))
        ShowWindowAsync(g_main_hwnd, SW_RESTORE);
    else
        ShowWindowAsync(g_main_hwnd, SW_SHOW);
    // Allow the main window's thread to take the foreground, then request it.
    DWORD main_tid = GetWindowThreadProcessId(g_main_hwnd, nullptr);
    AllowSetForegroundWindow(ASFW_ANY);
    SetForegroundWindow(g_main_hwnd);
    (void)main_tid;
}

// Trigger the real shutdown from the tray thread: post WM_CLOSE to the main
// window (a standard-range message AppCore *does* dispatch) so Ultralight tears
// down cleanly, then end this thread's own message loop.
static void RequestQuitFromTray() {
    g_real_quit = true;
    RemoveTrayIcon(g_tray_wnd);
    if (g_main_hwnd) PostMessageW(g_main_hwnd, WM_CLOSE, 0, 0);
    PostQuitMessage(0);
}

// --- Custom dark popup menu (no TrackPopupMenu) ---------------------------
// Discord/Spotify style: we create our own borderless popup window and draw
// everything ourselves. This is the only reliable way to get rid of
// TrackPopupMenu's white system border.
// Tray menu colours, kept in step with the UI palette in app.css
// (--bg-panel / --bg-hover / --text-primary / --border-color).
static const COLORREF kMenuBg       = RGB(27, 30, 37);    // #1B1E25
static const COLORREF kMenuBgHover  = RGB(42, 47, 57);    // #2A2F39
static const COLORREF kMenuText     = RGB(223, 227, 234); // #DFE3EA
static const COLORREF kMenuSep      = RGB(48, 53, 64);
static const COLORREF kMenuBorder   = RGB(56, 62, 74);

// Base metrics at 96 DPI (100% scaling), tuned to match native Win32 context
// menus. Every value is scaled to the target monitor's DPI at show time (see
// ShowDarkTrayMenu) so the popup matches the size of other apps' tray menus.
static const int kMenuItemH96     = 24;   // per-item height
static const int kMenuSepH96      = 7;    // separator strip height
static const int kMenuPadding96   = 2;    // top/bottom padding
static const int kMenuRadius96    = 8;    // corner radius
static const int kMenuTextLeft96  = 12;   // left text inset
static const int kMenuTextRight96 = 24;   // right inset (used for width calc)
static const int kMenuMinWidth96  = 120;  // minimum popup width

static const wchar_t* kDarkMenuClass = L"ODM_DarkTrayMenu";
static ATOM g_dark_menu_atom = 0;

struct DarkMenuItem {
    UINT id;
    std::wstring label;
    bool separator;
};

struct DarkMenuState {
    std::vector<DarkMenuItem> items;
    int  hoverIndex = -1;
    HWND owner = nullptr;     // tray window to post WM_COMMAND to

    // DPI-scaled metrics, computed once in ShowDarkTrayMenu.
    int   itemH    = kMenuItemH96;
    int   sepH     = kMenuSepH96;
    int   padding  = kMenuPadding96;
    int   radius   = kMenuRadius96;
    int   textLeft = kMenuTextLeft96;
    int   width    = kMenuMinWidth96;
    HFONT font     = nullptr;  // system menu font at this DPI; freed on destroy
};

static int ItemHeight(const DarkMenuState* st, const DarkMenuItem& it) {
    return it.separator ? st->sepH : st->itemH;
}

// Which item is at client Y? -1 if none (padding or separator gap).
static int ItemAtY(const DarkMenuState* st, int y) {
    int top = st->padding;
    for (int i = 0; i < (int)st->items.size(); ++i) {
        int h = ItemHeight(st, st->items[i]);
        if (y >= top && y < top + h) return i;
        top += h;
    }
    return -1;
}

static void RegisterDarkMenuClass() {
    if (g_dark_menu_atom) return;
    WNDCLASSEXW wc = {0};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = DefWindowProcW;  // subclassed per-instance below
    wc.hInstance     = GetModuleHandleW(nullptr);
    wc.hCursor       = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
    wc.hbrBackground = nullptr;          // we paint everything
    wc.lpszClassName = kDarkMenuClass;
    g_dark_menu_atom = RegisterClassExW(&wc);
}

static void PaintDarkMenu(HWND hwnd, DarkMenuState* st) {
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(hwnd, &ps);
    if (!hdc) return;

    RECT rc;
    GetClientRect(hwnd, &rc);
    int w = rc.right;
    int h = rc.bottom;

    // Filled dark background.
    HBRUSH bg = CreateSolidBrush(kMenuBg);
    FillRect(hdc, &rc, bg);
    DeleteObject(bg);

    // Thin border (drawn as a rounded rect outline).
    HPEN pen = CreatePen(PS_SOLID, 1, kMenuBorder);
    HPEN oldPen = (HPEN)SelectObject(hdc, pen);
    HBRUSH oldBr = (HBRUSH)SelectObject(hdc, GetStockBrush(NULL_BRUSH));
    HRGN clip = CreateRoundRectRgn(0, 0, w + 1, h + 1, st->radius, st->radius);
    SelectClipRgn(hdc, clip);
    RoundRect(hdc, 0, 0, w - 1, h - 1, st->radius, st->radius);
    SelectClipRgn(hdc, nullptr);
    DeleteObject(clip);
    SelectObject(hdc, oldBr);
    SelectObject(hdc, oldPen);
    DeleteObject(pen);

    // Labels use the system menu font stored on the state (at the target DPI).
    HFONT oldFont = st->font ? (HFONT)SelectObject(hdc, st->font) : nullptr;
    SetBkMode(hdc, TRANSPARENT);

    int y = st->padding;
    for (int i = 0; i < (int)st->items.size(); ++i) {
        const auto& it = st->items[i];
        int ih = ItemHeight(st, it);
        RECT r{0, y, w, y + ih};

        if (it.separator) {
            HPEN sp = CreatePen(PS_SOLID, 1, kMenuSep);
            HPEN op = (HPEN)SelectObject(hdc, sp);
            int my = y + ih / 2;
            MoveToEx(hdc, st->textLeft, my, nullptr);
            LineTo(hdc, w - st->textLeft, my);
            SelectObject(hdc, op);
            DeleteObject(sp);
        } else {
            if (i == st->hoverIndex) {
                HBRUSH hb = CreateSolidBrush(kMenuBgHover);
                FillRect(hdc, &r, hb);
                DeleteObject(hb);
            }
            SetTextColor(hdc, kMenuText);
            RECT rt = r;
            rt.left += st->textLeft;
            DrawTextW(hdc, it.label.c_str(), -1, &rt,
                      DT_VCENTER | DT_SINGLELINE | DT_LEFT);
        }
        y += ih;
    }

    if (oldFont) SelectObject(hdc, oldFont);
    EndPaint(hwnd, &ps);
}

static LRESULT CALLBACK DarkMenuProc(HWND hwnd, UINT msg,
                                     WPARAM wp, LPARAM lp) {
    DarkMenuState* st = reinterpret_cast<DarkMenuState*>(
        GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
        case WM_PAINT:
            if (st) PaintDarkMenu(hwnd, st);
            return 0;

        case WM_ERASEBKGND:
            return 1;   // we paint everything in WM_PAINT

        case WM_MOUSEMOVE: {
            if (!st) break;
            int x = GET_X_LPARAM(lp);
            int y = GET_Y_LPARAM(lp);
            int idx = ItemAtY(st, y);
            // Skip separators — they are not selectable.
            if (idx >= 0 && st->items[idx].separator) idx = -1;
            if (idx != st->hoverIndex) {
                st->hoverIndex = idx;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            // Track mouse leave so we can clear hover when the cursor exits.
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tme);
            return 0;
        }

        case WM_MOUSELEAVE:
            if (st && st->hoverIndex != -1) {
                st->hoverIndex = -1;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;

        // The popup owns no class cursor logic of its own beyond IDC_ARROW;
        // answer WM_SETCURSOR explicitly so the cursor never falls through
        // to whatever shape it previously had (which is how the "busy"
        // cursor used to leak onto the menu).
        case WM_SETCURSOR:
            SetCursor(LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW)));
            return TRUE;

        // Dismiss exactly like a real menu: when the user clicks anywhere
        // else, another window becomes active and we get WA_INACTIVE.
        // (This replaces the old SetCapture approach, which left the popup
        // shown-but-not-active so the first click was eaten by activation.)
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE) {
                DestroyWindow(hwnd);
                return 0;
            }
            break;

        case WM_LBUTTONUP: {
            if (!st) break;
            int y = GET_Y_LPARAM(lp);
            int idx = ItemAtY(st, y);
            if (idx >= 0 && !st->items[idx].separator) {
                UINT id = st->items[idx].id;
                // Post command to the tray owner window (same IDs as before
                // so the existing WM_COMMAND handler picks it up).
                if (st->owner)
                    PostMessageW(st->owner, WM_COMMAND, id, 0);
            }
            DestroyWindow(hwnd);
            return 0;
        }

        case WM_RBUTTONUP:
            // Right-click anywhere on the popup also dismisses it.
            DestroyWindow(hwnd);
            return 0;

        case WM_KEYDOWN: {
            if (wp == VK_ESCAPE) {
                DestroyWindow(hwnd);
                return 0;
            }
            if (!st) break;
            // Arrow keys move the highlight across selectable items...
            if (wp == VK_UP || wp == VK_DOWN) {
                int n = (int)st->items.size();
                int dir = (wp == VK_DOWN) ? 1 : -1;
                int idx = st->hoverIndex;
                for (int step = 0; step < n; ++step) {
                    idx = (idx + dir + n) % n;
                    if (!st->items[idx].separator) break;
                }
                if (idx != st->hoverIndex && !st->items[idx].separator) {
                    st->hoverIndex = idx;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            // ...and Enter activates the highlighted item.
            if (wp == VK_RETURN) {
                int idx = st->hoverIndex;
                if (idx >= 0 && !st->items[idx].separator && st->owner)
                    PostMessageW(st->owner, WM_COMMAND, st->items[idx].id, 0);
                DestroyWindow(hwnd);
                return 0;
            }
            break;
        }

        case WM_DESTROY:
            if (g_menu_wnd == hwnd) g_menu_wnd = nullptr;
            if (st) {
                // Clear the GWLP_USERDATA before deleting so any reentrant
                // message during destruction doesn't dereference freed memory.
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                if (st->font) DeleteObject(st->font);
                delete st;
            }
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// Per-monitor DPI of the monitor a window currently occupies. The value honors
// the window's DPI-awareness context, so it stays consistent with how the shell
// scales the window (no double-scaling). Falls back to the device DPI, then 96.
static UINT MenuDpiForWindow(HWND hwnd) {
    using GetDpiForWindowFn = UINT (WINAPI*)(HWND);
    static GetDpiForWindowFn pGetDpiForWindow =
        reinterpret_cast<GetDpiForWindowFn>(GetProcAddress(
            GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"));
    if (pGetDpiForWindow) {
        UINT dpi = pGetDpiForWindow(hwnd);
        if (dpi) return dpi;
    }
    UINT dpi = 96;
    if (HDC dc = GetDC(hwnd)) {
        int lp = GetDeviceCaps(dc, LOGPIXELSX);
        if (lp) dpi = (UINT)lp;
        ReleaseDC(hwnd, dc);
    }
    return dpi;
}

// The exact system menu font at the given DPI, so labels match native menus.
static HFONT CreateMenuFontForDpi(UINT dpi) {
    NONCLIENTMETRICSW ncm{};
    ncm.cbSize = sizeof(ncm);

    using SPIForDpiFn = BOOL (WINAPI*)(UINT, UINT, PVOID, UINT, UINT);
    static SPIForDpiFn pSPIForDpi =
        reinterpret_cast<SPIForDpiFn>(GetProcAddress(
            GetModuleHandleW(L"user32.dll"), "SystemParametersInfoForDpi"));

    bool ok = false;
    if (pSPIForDpi)
        ok = pSPIForDpi(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0, dpi) != FALSE;
    if (!ok &&
        SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0)) {
        // Older OS: metrics come back at the system DPI; rescale to target.
        UINT sysDpi = 96;
        if (HDC dc = GetDC(nullptr)) {
            int lp = GetDeviceCaps(dc, LOGPIXELSY);
            if (lp) sysDpi = (UINT)lp;
            ReleaseDC(nullptr, dc);
        }
        if (sysDpi)
            ncm.lfMenuFont.lfHeight =
                MulDiv(ncm.lfMenuFont.lfHeight, (int)dpi, (int)sysDpi);
        ok = true;
    }
    if (ok)
        return CreateFontIndirectW(&ncm.lfMenuFont);

    // Last resort: Segoe UI at ~9pt for this DPI.
    int h = -MulDiv(9, (int)dpi, 72);
    return CreateFontW(h, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                       DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
}

// Show the custom dark popup at screen point pt; commands go to `owner`.
// Only one menu may exist at a time: if the shell delivers duplicate
// notifications (e.g. both WM_CONTEXTMENU and a legacy WM_RBUTTONUP), the
// old popup is replaced instead of stacking an identical copy underneath —
// stacked copies were the reason the menu appeared to "not disappear" on the
// first click.
static void ShowDarkTrayMenu(HWND owner, POINT pt) {
    RegisterDarkMenuClass();

    if (g_menu_wnd && IsWindow(g_menu_wnd))
        DestroyWindow(g_menu_wnd);
    g_menu_wnd = nullptr;

    auto* st = new DarkMenuState();
    st->owner = owner;
    st->items.push_back({ID_TRAY_OPEN, L"Open ODM", false});
    st->items.push_back({ID_TRAY_SEP,  L"",         true});
    st->items.push_back({ID_TRAY_QUIT, L"Quit",     false});

    // Create the popup first (hidden) so we can query the DPI of the monitor it
    // actually lands on, then size everything to match native menus. The tray
    // thread is Per-Monitor-Aware (see TrayThreadMain), so GetDpiForWindow
    // returns the true per-monitor DPI and the popup is rendered crisply rather
    // than being bitmap-stretched (over-enlarged) by the shell.
    HWND popup = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        kDarkMenuClass, L"",
        WS_POPUP,
        pt.x, pt.y, kMenuMinWidth96, kMenuItemH96,
        nullptr, nullptr, GetModuleHandleW(nullptr),
        nullptr);
    if (!popup) { delete st; return; }

    // Attach state and subclass the proc (so each instance has its own
    // GWLP_USERDATA-backed DarkMenuState without a global).
    SetWindowLongPtrW(popup, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
    SetWindowLongPtrW(popup, GWLP_WNDPROC,
                      reinterpret_cast<LONG_PTR>(DarkMenuProc));

    // Resolve the popup's DPI and derive every metric from it.
    UINT dpi = MenuDpiForWindow(popup);
    st->sepH     = MulDiv(kMenuSepH96,     (int)dpi, 96);
    st->padding  = MulDiv(kMenuPadding96,  (int)dpi, 96);
    st->radius   = MulDiv(kMenuRadius96,   (int)dpi, 96);
    st->textLeft = MulDiv(kMenuTextLeft96, (int)dpi, 96);
    st->font     = CreateMenuFontForDpi(dpi);

    // Measure the system menu font to size rows and width like a native menu.
    int textH = 0, maxTextW = 0;
    if (HDC dc = GetDC(popup)) {
        HFONT oldF = st->font ? (HFONT)SelectObject(dc, st->font) : nullptr;
        TEXTMETRICW tm{};
        if (GetTextMetricsW(dc, &tm)) textH = tm.tmHeight;
        for (const auto& it : st->items) {
            if (it.separator) continue;
            SIZE sz{};
            if (GetTextExtentPoint32W(dc, it.label.c_str(),
                                      (int)it.label.size(), &sz) && sz.cx > maxTextW)
                maxTextW = sz.cx;
        }
        if (oldF) SelectObject(dc, oldF);
        ReleaseDC(popup, dc);
    }
    int rowMin = MulDiv(kMenuItemH96, (int)dpi, 96);
    int rowFit = textH + MulDiv(8, (int)dpi, 96);
    st->itemH  = rowMin > rowFit ? rowMin : rowFit;

    int width = maxTextW + st->textLeft + MulDiv(kMenuTextRight96, (int)dpi, 96);
    int minW  = MulDiv(kMenuMinWidth96, (int)dpi, 96);
    if (width < minW) width = minW;
    st->width = width;

    // Total height from the (now DPI-scaled) metrics.
    int h = st->padding * 2;
    for (const auto& it : st->items)
        h += ItemHeight(st, it);

    // Keep the menu on-screen relative to the monitor at the cursor.
    HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(mon, &mi);
    if (pt.x + width > mi.rcMonitor.right)  pt.x = mi.rcMonitor.right - width;
    if (pt.y + h     > mi.rcMonitor.bottom) pt.y = mi.rcMonitor.bottom - h;
    if (pt.x < mi.rcMonitor.left)           pt.x = mi.rcMonitor.left;
    if (pt.y < mi.rcMonitor.top)            pt.y = mi.rcMonitor.top;

    // Apply the final position/size and the rounded-corner region.
    SetWindowPos(popup, nullptr, pt.x, pt.y, width, h,
                 SWP_NOZORDER | SWP_NOACTIVATE);
    HRGN rgn = CreateRoundRectRgn(0, 0, width + 1, h + 1,
                                  st->radius, st->radius);
    SetWindowRgn(popup, rgn, TRUE);

    g_menu_wnd = popup;

    // Behave like a real menu: become the foreground/active window. This is
    // safe here because we are NOT inside the shell's tray notification
    // callback (TrayWndProc defers to WM_ODM_TRAY_MENU), and the user just
    // produced an input event, so the foreground lock is satisfied. Once
    // active, losing activation (click anywhere else) dismisses the menu via
    // WM_ACTIVATE — no mouse capture needed.
    ShowWindow(popup, SW_SHOWNOACTIVATE);
    SetForegroundWindow(popup);
    SetActiveWindow(popup);
}

// Window procedure for the hidden tray-owner window (runs on the tray thread).
static LRESULT CALLBACK TrayWndProc(HWND hwnd, UINT msg,
                                    WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_ODM_TRAY: {
            // The shell delivers this notification synchronously (explorer is
            // waiting on us). Do NO real work here: window creation and
            // SetForegroundWindow from inside this callback contend with
            // explorer's own foreground-thread handling, which is exactly
            // what produced the "app not responding" busy cursor over the
            // tray. Post a deferred message to our own queue and return at
            // once; the deferred handler below runs outside the callback.
            UINT event = LOWORD(lParam);
            if (event == NIN_SELECT || event == NIN_KEYSELECT ||
                event == NIN_BALLOONUSERCLICK ||
                event == WM_LBUTTONUP || event == WM_LBUTTONDBLCLK) {
                PostMessageW(hwnd, WM_ODM_TRAY_OPEN, 0, 0);
            } else if (event == WM_CONTEXTMENU || event == WM_RBUTTONUP) {
                POINT pt;
                GetCursorPos(&pt);
                PostMessageW(hwnd, WM_ODM_TRAY_MENU, 0,
                             MAKELPARAM(pt.x, pt.y));
            }
            return 0;
        }

        case WM_ODM_TRAY_OPEN:
            ShowMainWindowFromTray();
            return 0;

        case WM_ODM_TRAY_MENU: {
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ShowDarkTrayMenu(hwnd, pt);
            return 0;
        }

        case WM_ODM_TRAY_NOTIFY: {
            auto* payload = reinterpret_cast<TrayNotifyPayload*>(lParam);
            if (payload) {
                if (g_tray_added) {
                    NOTIFYICONDATAW nid{};
                    nid.cbSize      = sizeof(nid);
                    nid.hWnd        = hwnd;
                    nid.uID         = ODM_TRAY_UID;
                    nid.uFlags      = NIF_INFO;
                    // Mute the shell's default balloon sound because sound is
                    // controlled explicitly via the user's Options toggle.
                    nid.dwInfoFlags = NIIF_INFO | NIIF_NOSOUND;
                    wcsncpy_s(nid.szInfoTitle, payload->title.c_str(), _TRUNCATE);
                    wcsncpy_s(nid.szInfo,      payload->body.c_str(),  _TRUNCATE);
                    Shell_NotifyIconW(NIM_MODIFY, &nid);
                }
                delete payload;
            }
            return 0;
        }

        case WM_COMMAND:
            switch (LOWORD(wParam)) {
                case ID_TRAY_OPEN:
                    ShowMainWindowFromTray();
                    return 0;
                case ID_TRAY_QUIT:
                    RequestQuitFromTray();
                    return 0;
            }
            break;

        case WM_DESTROY:
            RemoveTrayIcon(hwnd);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// Entry point for the dedicated tray thread: creates a hidden window, adds the
// tray icon, and pumps its own (unfiltered) message loop.
static void TrayThreadMain() {
    g_tray_tid = GetCurrentThreadId();

    // Render this thread's popups Per-Monitor-Aware so the tray menu is sized by
    // the real monitor DPI and drawn crisply, instead of being bitmap-stretched
    // (over-enlarged/blurry) by the shell. This is per-thread, so the main
    // Ultralight window/thread is unaffected. The literal PER_MONITOR_AWARE_V2
    // handle (-4) avoids depending on newer SDK headers.
    using SetThreadDpiFn = HANDLE (WINAPI*)(HANDLE);
    if (auto pSetThreadDpi = reinterpret_cast<SetThreadDpiFn>(GetProcAddress(
            GetModuleHandleW(L"user32.dll"), "SetThreadDpiAwarenessContext")))
        pSetThreadDpi(reinterpret_cast<HANDLE>(static_cast<INT_PTR>(-4)));

    const wchar_t* kClass = L"ODM_TrayHiddenWindow";
    WNDCLASSEXW wc = {0};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = TrayWndProc;
    wc.hInstance     = GetModuleHandleW(nullptr);
    wc.lpszClassName = kClass;
    RegisterClassExW(&wc);

    g_tray_wnd = CreateWindowExW(0, kClass, L"ODM Tray",
                                 0, 0, 0, 0, 0,
                                 HWND_MESSAGE, nullptr,
                                 wc.hInstance, nullptr);
    if (!g_tray_wnd) return;

    AddTrayIcon(g_tray_wnd);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    RemoveTrayIcon(g_tray_wnd);
    DestroyWindow(g_tray_wnd);
    g_tray_wnd = nullptr;
}

// Main-window subclass: only intercepts the title-bar (X) to hide to tray.
static LRESULT CALLBACK ODMWndProc(HWND hwnd, UINT msg,
                                   WPARAM wParam, LPARAM lParam) {
    if (msg == WM_CLOSE && !g_real_quit) {
        ShowWindow(hwnd, SW_HIDE);
        return 0;
    }
    if (msg == WM_DPICHANGED) {
        ApplyWindowIconsForDpi(hwnd, HIWORD(wParam));
    }
    return CallWindowProcW(g_orig_wndproc, hwnd, msg, wParam, lParam);
}
// Register or remove ODM from the current user's Windows startup Run key so
// Windows launches ODM minimized to the system tray at login.
static void SetStartWithWindows(bool enabled) {
    static constexpr const wchar_t* kRunKey =
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
    static constexpr const wchar_t* kValueName = L"OpenDownloadManager";

    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &key) != ERROR_SUCCESS)
        return;

    if (enabled) {
        wchar_t exe[MAX_PATH] = {0};
        DWORD len = GetModuleFileNameW(nullptr, exe, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
            std::wstring cmd = L"\"";
            cmd += exe;
            cmd += L"\" --minimized";
            RegSetValueExW(key, kValueName, 0, REG_SZ,
                           reinterpret_cast<const BYTE*>(cmd.c_str()),
                           static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t)));
        }
    } else {
        RegDeleteValueW(key, kValueName);
    }
    RegCloseKey(key);
}

// Read a text file up to max_bytes, decoding UTF-16 LE BOM or stripping UTF-8 BOM.
static std::string ReadTextFileUtf8(const std::wstring& wpath, size_t max_bytes = 4 * 1024 * 1024) {
    HANDLE h = CreateFileW(wpath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};

    LARGE_INTEGER sz{};
    std::string raw;
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0) {
        const size_t to_read = static_cast<size_t>(
            std::min<long long>(sz.QuadPart, static_cast<long long>(max_bytes)));
        raw.resize(to_read);
        DWORD got = 0;
        if (ReadFile(h, raw.data(), static_cast<DWORD>(to_read), &got, nullptr)) {
            raw.resize(got);
        } else {
            raw.clear();
        }
    }
    CloseHandle(h);
    if (raw.empty()) return {};

    // UTF-16 LE BOM
    if (raw.size() >= 2 &&
        static_cast<unsigned char>(raw[0]) == 0xFF &&
        static_cast<unsigned char>(raw[1]) == 0xFE) {
        const size_t wchars = (raw.size() - 2) / 2;
        std::wstring ws(wchars, L'\0');
        memcpy(ws.data(), raw.data() + 2, wchars * sizeof(wchar_t));
        return WideToUtf8(ws.c_str());
    }
    // UTF-8 BOM
    if (raw.size() >= 3 &&
        static_cast<unsigned char>(raw[0]) == 0xEF &&
        static_cast<unsigned char>(raw[1]) == 0xBB &&
        static_cast<unsigned char>(raw[2]) == 0xBF) {
        raw.erase(0, 3);
    }
    return raw;
}

// Extract unique http:// and https:// URLs from arbitrary text (dragged links,
// clipboard contents, .url/.txt files).
static void ExtractHttpUrlsFromText(const std::string& text,
                                    std::vector<std::string>& out) {
    auto add_unique = [&](std::string u) {
        while (!u.empty()) {
            const char back = u.back();
            if (back == '"' || back == '\'' || back == '>' || back == ')' ||
                back == ']' || back == ',' || back == ';' || back == '.') {
                u.pop_back();
            } else {
                break;
            }
        }
        if (u.size() < 10) return;
        for (const auto& existing : out) {
            if (existing == u) return;
        }
        out.push_back(std::move(u));
    };

    auto starts_http = [&](size_t pos) -> size_t {
        auto match = [&](const char* pref, size_t n) {
            if (pos + n > text.size()) return false;
            for (size_t i = 0; i < n; ++i) {
                if (std::tolower(static_cast<unsigned char>(text[pos + i])) != pref[i])
                    return false;
            }
            return true;
        };
        if (match("https://", 8)) return 8;
        if (match("http://", 7))  return 7;
        return 0;
    };

    for (size_t i = 0; i < text.size(); ) {
        const size_t plen = starts_http(i);
        if (!plen) { ++i; continue; }
        size_t j = i + plen;
        while (j < text.size()) {
            const unsigned char c = static_cast<unsigned char>(text[j]);
            if (c <= 0x20 || c == '"' || c == '\'' || c == '<' || c == '>') break;
            ++j;
        }
        if (j > i + plen) {
            add_unique(text.substr(i, j - i));
        }
        i = j;
    }
}

static bool HasExtensionCI(const std::wstring& path, const wchar_t* ext) {
    const size_t elen = wcslen(ext);
    if (path.size() < elen) return false;
    return CompareStringOrdinal(path.c_str() + path.size() - elen, static_cast<int>(elen),
                                ext, static_cast<int>(elen), TRUE) == CSTR_EQUAL;
}

static std::string ReadGlobalWideAsUtf8(HGLOBAL hglb) {
    if (!hglb) return {};
    const SIZE_T bytes = GlobalSize(hglb);
    const auto* w = static_cast<const wchar_t*>(GlobalLock(hglb));
    if (!w) return {};
    const size_t max_chars = bytes / sizeof(wchar_t);
    size_t len = 0;
    while (len < max_chars && w[len] != L'\0') ++len;
    std::wstring ws(w, len);
    GlobalUnlock(hglb);
    return WideToUtf8(ws.c_str());
}

static std::string ReadGlobalAnsiAsUtf8(HGLOBAL hglb) {
    if (!hglb) return {};
    const SIZE_T bytes = GlobalSize(hglb);
    const auto* a = static_cast<const char*>(GlobalLock(hglb));
    if (!a) return {};
    size_t len = 0;
    while (len < bytes && a[len] != '\0') ++len;
    std::string s(a, len);
    GlobalUnlock(hglb);
    return s;
}

// Inspect an OLE IDataObject dropped from a browser or Explorer and collect
// any http(s) URLs. Supports browser links (UniformResourceLocatorW/A), plain
// URL text (CF_UNICODETEXT/CF_TEXT), and .url/.txt files (CF_HDROP).
static void ExtractUrlsFromDataObject(IDataObject* data_obj,
                                      std::vector<std::string>& out,
                                      bool peek_only) {
    if (!data_obj) return;
    static const CLIPFORMAT cf_url_w =
        static_cast<CLIPFORMAT>(RegisterClipboardFormatW(L"UniformResourceLocatorW"));
    static const CLIPFORMAT cf_url_a =
        static_cast<CLIPFORMAT>(RegisterClipboardFormatW(L"UniformResourceLocator"));

    auto try_format = [&](CLIPFORMAT cf, bool is_wide) -> bool {
        if (!cf) return false;
        FORMATETC fmt{cf, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        STGMEDIUM stg{};
        if (FAILED(data_obj->GetData(&fmt, &stg))) return false;
        std::string txt = is_wide ? ReadGlobalWideAsUtf8(stg.hGlobal)
                                  : ReadGlobalAnsiAsUtf8(stg.hGlobal);
        ReleaseStgMedium(&stg);
        const size_t before = out.size();
        ExtractHttpUrlsFromText(txt, out);
        return out.size() > before;
    };

    if (try_format(cf_url_w, true))  return;
    if (try_format(cf_url_a, false)) return;
    if (try_format(CF_UNICODETEXT, true)) return;
    if (try_format(CF_TEXT, false)) return;

    FORMATETC hdrop_fmt{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM stg{};
    if (SUCCEEDED(data_obj->GetData(&hdrop_fmt, &stg))) {
        HDROP hdrop = static_cast<HDROP>(GlobalLock(stg.hGlobal));
        if (hdrop) {
            const UINT count = DragQueryFileW(hdrop, 0xFFFFFFFF, nullptr, 0);
            for (UINT i = 0; i < count; ++i) {
                const UINT len = DragQueryFileW(hdrop, i, nullptr, 0);
                if (len == 0) continue;
                std::wstring wp(len, L'\0');
                DragQueryFileW(hdrop, i, wp.data(), len + 1);
                const bool is_url_file = HasExtensionCI(wp, L".url");
                const bool is_txt_file = HasExtensionCI(wp, L".txt");
                if (!is_url_file && !is_txt_file) continue;
                if (peek_only) {
                    out.push_back("https://placeholder.local/");
                    break;
                }
                if (is_url_file) {
                    wchar_t url_buf[4096] = {};
                    GetPrivateProfileStringW(L"InternetShortcut", L"URL", L"",
                                             url_buf, 4096, wp.c_str());
                    if (url_buf[0] != L'\0')
                        ExtractHttpUrlsFromText(WideToUtf8(url_buf), out);
                } else {
                    ExtractHttpUrlsFromText(ReadTextFileUtf8(wp), out);
                }
            }
            GlobalUnlock(stg.hGlobal);
        }
        ReleaseStgMedium(&stg);
    }
}

// Native OLE drop target registered on the main window so links dragged from
// Chrome/Edge/Firefox (or .url/.txt lists from Explorer) can be dropped onto
// ODM even though Ultralight does not register its own IDropTarget.
class ODMLinkDropTarget : public IDropTarget {
public:
    explicit ODMLinkDropTarget(ODMApp* app) : app_(app) {}

    void Detach() { app_ = nullptr; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IDropTarget) {
            *ppv = static_cast<IDropTarget*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(InterlockedIncrement(&ref_count_));
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = static_cast<ULONG>(InterlockedDecrement(&ref_count_));
        if (n == 0) delete this;
        return n;
    }

    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* pDataObj, DWORD, POINTL,
                                        DWORD* pdwEffect) override {
        if (!pdwEffect) return E_INVALIDARG;
        hovering_ = false;
        // Never accept our own outgoing file drag back onto ODM's window.
        if (!app_ || app_->IsFileDragActive()) {
            *pdwEffect = DROPEFFECT_NONE;
            return S_OK;
        }
        std::vector<std::string> urls;
        ExtractUrlsFromDataObject(pDataObj, urls, /*peek_only=*/true);
        if (!urls.empty()) {
            hovering_ = true;
            app_->OnLinkDragHover(true);
            *pdwEffect = (*pdwEffect & DROPEFFECT_COPY) ? DROPEFFECT_COPY : DROPEFFECT_LINK;
        } else {
            *pdwEffect = DROPEFFECT_NONE;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DragOver(DWORD, POINTL, DWORD* pdwEffect) override {
        if (!pdwEffect) return E_INVALIDARG;
        if (!app_ || app_->IsFileDragActive() || !hovering_) {
            *pdwEffect = DROPEFFECT_NONE;
            return S_OK;
        }
        *pdwEffect = (*pdwEffect & DROPEFFECT_COPY) ? DROPEFFECT_COPY : DROPEFFECT_LINK;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DragLeave() override {
        if (hovering_ && app_) {
            app_->OnLinkDragHover(false);
        }
        hovering_ = false;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Drop(IDataObject* pDataObj, DWORD, POINTL,
                                   DWORD* pdwEffect) override {
        if (!pdwEffect) return E_INVALIDARG;
        const bool was_hovering = hovering_;
        hovering_ = false;
        if (was_hovering && app_) app_->OnLinkDragHover(false);
        if (!app_ || app_->IsFileDragActive()) {
            *pdwEffect = DROPEFFECT_NONE;
            return S_OK;
        }
        std::vector<std::string> urls;
        ExtractUrlsFromDataObject(pDataObj, urls, /*peek_only=*/false);
        if (!urls.empty()) {
            *pdwEffect = (*pdwEffect & DROPEFFECT_COPY) ? DROPEFFECT_COPY : DROPEFFECT_LINK;
            app_->OnDroppedUrls(urls);
        } else {
            *pdwEffect = DROPEFFECT_NONE;
        }
        return S_OK;
    }

private:
    LONG    ref_count_ = 1;
    ODMApp* app_       = nullptr;
    bool    hovering_  = false;
};
#endif // _WIN32

// Map a filename/job_type to its category subfolder name (matching
// getFileCategory() in assets/app.js). Returns "" for uncategorized files.
static std::string CategorySubfolderFor(const std::string& filename,
                                        const std::string& job_type) {
    std::string ext;
    const size_t dot = filename.find_last_of('.');
    if (dot != std::string::npos && dot + 1 < filename.size()) {
        ext = filename.substr(dot + 1);
        std::transform(ext.begin(), ext.end(), ext.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    }
    auto in = [&](std::initializer_list<const char*> list) {
        for (const char* s : list) {
            if (ext == s) return true;
        }
        return false;
    };
    if (in({"mp3", "wav", "flac", "ogg", "m4a", "aac", "wma"})) return "Music";
    if (in({"zip", "rar", "7z", "tar", "gz", "bz2", "zipx"}))   return "Compressed";
    if (in({"mp4", "mkv", "avi", "mov", "flv", "wmv", "webm", "m4v"})) return "Videos";
    if (in({"exe", "msi", "bat", "sh", "app", "dmg", "bin", "com"}))   return "Programs";
    if (in({"pdf", "doc", "docx", "xls", "xlsx", "ppt", "pptx", "txt", "rtf", "odt", "csv"})) return "Documents";
    if (in({"apk"})) return "APKs";
    if (in({"png", "jpg", "jpeg", "gif", "svg", "webp", "bmp", "ico", "tiff"})) return "Images";
    if (job_type == "hls" || job_type == "dash" ||
        job_type == "ytdlp" || job_type == "ytdlp-direct") {
        return "Videos";
    }
    return {};
}

ODMApp::ODMApp(bool start_minimized) {
    using namespace ultralight;

#if defined(_WIN32)
    // Raise the system timer resolution to 1ms for the lifetime of the app.
    //
    // Windows' default timer granularity is 15.6ms, so Ultralight's 16.67ms
    // animation timer rounds up to 15.6 or 31.2ms: measured in-app, CSS
    // animations and requestAnimationFrame ran at ~49 Hz with regular 30-35ms
    // steps. With 1ms resolution they tick evenly (browsers request the same
    // resolution for exactly this reason).
    //
    // NOTE: this does NOT lift the render frame rate. The bundled Ultralight
    // is the Free edition, which caps every View at 60 FPS
    // (ULTRALIGHT_EDITION_MAX_FPS in Ultralight/Config.h). On a 100 Hz display
    // a 16.67ms cap lands on every second refresh, so the window renders a
    // steady ~50 FPS while the same page in a browser runs at 100. That gap is
    // the drag "smoothness" difference and it cannot be closed from our side;
    // paint cost is only ~3.4ms of each ~20ms frame.
    timeBeginPeriod(1);
#endif

    app_ = App::Create();
    app_->set_listener(this);

    unsigned int win_flags = kWindowFlags_Titled | kWindowFlags_Resizable |
                             kWindowFlags_Maximizable;
    if (start_minimized) win_flags |= kWindowFlags_Hidden;
    window_ = Window::Create(app_->main_monitor(), 1100, 720, false, win_flags);
    // Concatenated at compile time from the CMake project version, the same
    // define the bridge reports and the update check compares against — so
    // the number in the title bar cannot drift from the build it belongs to.
    window_->SetTitle("ODM - Open Download Manager v" ODM_VERSION);
    window_->set_listener(this);

#if defined(_WIN32)
    // Enable dark title bar on Windows 10/11.
    HWND hwnd = static_cast<HWND>(window_->native_handle());
    if (hwnd) {
        BOOL dark = TRUE;
        // DWMWA_USE_IMMERSIVE_DARK_MODE = 20 (Win 10 20H1+) or 19 (older).
        if (FAILED(DwmSetWindowAttribute(hwnd, 20, &dark, sizeof(dark))))
            DwmSetWindowAttribute(hwnd, 19, &dark, sizeof(dark));

        // DWMWA_CAPTION_COLOR = 35 (Win 11 22000+): set the title bar color
        // to match --bg-main so they look unified.
        COLORREF caption_color = RGB(21, 23, 28); // #15171C, == --bg-main
        DwmSetWindowAttribute(hwnd, 35, &caption_color, sizeof(caption_color));

        // Add the minimize button (Ultralight's WindowFlags has no kWindowFlags_Minimizable).
        {
            LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
            if (!(style & WS_MINIMIZEBOX))
                SetWindowLongPtrW(hwnd, GWL_STYLE, style | WS_MINIMIZEBOX);
        }

        // Set a dark background brush to prevent white flash on resize.
        HBRUSH bg = CreateSolidBrush(RGB(21, 23, 28)); // #15171C, == --bg-main
        HBRUSH old = (HBRUSH)SetClassLongPtr(hwnd, GCLP_HBRBACKGROUND, (LONG_PTR)bg);
        if (old) DeleteObject(old);

        // Load and apply the app icon from the embedded resource
        // (icons/odm.ico, resource ID 1 in app.rc). Ultralight's window
        // class has no icon of its own, so without this the title bar,
        // Alt+Tab, and system tray all show the generic Windows default
        // icon. The file holds frames from 16 through 256; the size has to
        // be this window's DPI, because a 32px bitmap enlarged by the shell
        // is what made the icon look blocky.
        ApplyWindowIconsForDpi(hwnd, 0);

        // Minimize-to-tray: subclass the window so the title-bar (X) hides the
        // window to the system tray instead of quitting.
        g_main_hwnd = hwnd;
        g_orig_wndproc = reinterpret_cast<WNDPROC>(
            SetWindowLongPtrW(hwnd, GWLP_WNDPROC,
                              reinterpret_cast<LONG_PTR>(ODMWndProc)));

        // Own the tray icon on a dedicated thread with its own message loop so
        // its click notifications are always delivered (AppCore's run loop does
        // not reliably dispatch WM_APP-range messages to the main window).
        tray_thread_ = std::thread(TrayThreadMain);

        // Register a native OLE IDropTarget so links dragged from external
        // browsers (or .url/.txt files from Explorer) can be dropped onto ODM.
        auto* dt = new ODMLinkDropTarget(this);
        if (SUCCEEDED(RegisterDragDrop(hwnd, dt))) {
            drop_target_ = dt;
        } else {
            dt->Release();
        }
    }
#endif

    overlay_ = Overlay::Create(window_, window_->width(), window_->height(), 0, 0);
    overlay_->view()->set_view_listener(this);
    overlay_->view()->set_load_listener(this);

    // An out-of-date yt-dlp is the one thing that reliably breaks YouTube
    // support months after a release. Checked at most weekly, off-thread,
    // and silent either way — nothing here depends on it succeeding.
    ytdlp::SelfUpdateAsync();

    // Check GitHub releases once a day off-thread; when a newer version is
    // available the top bar offers a one-click in-app update (falling back to
    // the releases page when no Windows package asset is attached).
    updates::CheckAsync(
        [mail = mail_, slot = update_slot_](const updates::ReleaseInfo& info) {
            {
                std::lock_guard<std::mutex> lk(slot->mtx);
                slot->info = info;
            }
            std::ostringstream js;
            js << "if (window.UI && UI.onUpdateAvailable) UI.onUpdateAvailable('"
               << EscapeJS(info.version) << "', "
               << (!info.download_url.empty() ? "true" : "false") << ");";
            mail->PostJS(js.str());   // no-op in the page if it isn't up yet
        });

    overlay_->view()->LoadURL("file:///index.html");

    // Start the browser bridge (Chrome extension -> this app). If the port is
    // unavailable the app simply runs without the bridge.
#if defined(_WIN32)
    hwnd_ = window_->native_handle();
#endif
    bridge_.SetExtensionVersion(updates::ReadBundledExtensionVersion());
    bridge_.Start(47923, [this](const BridgePayload& p) {
        OnExternalDownload(p);
    });
}

ODMApp::~ODMApp() {
    // Normally OnClose already did this; repeat it for the paths that tear the
    // app down without one, so no detached worker can post into a dying app.
    mail_->Close();
#if defined(_WIN32)
    if (drop_target_) {
        auto* dt = static_cast<ODMLinkDropTarget*>(drop_target_);
        dt->Detach();
        if (hwnd_) RevokeDragDrop(static_cast<HWND>(hwnd_));
        dt->Release();
        drop_target_ = nullptr;
    }
    // Ensure the tray thread has exited (normally it stops during OnClose).
    if (tray_thread_.joinable()) {
        if (g_tray_tid) PostThreadMessageW(g_tray_tid, WM_QUIT, 0, 0);
        tray_thread_.join();
    }
    timeEndPeriod(1);   // release the 1ms timer resolution taken in the ctor
#endif
}

void ODMApp::Run() { app_->Run(); }

// --- Window / view / app listeners ----------------------------------------

void ODMApp::OnClose(ultralight::Window*) {
#if defined(_WIN32)
    if (drop_target_) {
        auto* dt = static_cast<ODMLinkDropTarget*>(drop_target_);
        dt->Detach();
        if (hwnd_) RevokeDragDrop(static_cast<HWND>(hwnd_));
        dt->Release();
        drop_target_ = nullptr;
    }
    // Stop the tray thread (it removes the icon as it exits) and join it.
    if (tray_thread_.joinable()) {
        if (g_tray_tid) PostThreadMessageW(g_tray_tid, WM_QUIT, 0, 0);
        tray_thread_.join();
    }
#endif
    // Stop the bridge first so no new hand-offs arrive while we tear down.
    bridge_.Stop();
    for (auto& kv : jobs_) {
        kv.second->suppress_callbacks.store(true);
        kv.second->Stop();
    }
    for (auto& kv : jobs_) {
        kv.second->WaitForCompletion();
    }
    jobs_.clear();
    // Last: the engines above are joined, but the detached probe / MediaInfo /
    // resolver / "Open with" workers are not and may still be running. Closing
    // the mailbox makes whatever they post from here on a no-op, so none of
    // them can touch members that are about to be destroyed.
    mail_->Close();
    app_->Quit();
}

void ODMApp::OnResize(ultralight::Window* window,
                      uint32_t width, uint32_t height) {
    if (overlay_) overlay_->Resize(width, height);
}

void ODMApp::OnChangeCursor(ultralight::View*, ultralight::Cursor cursor) {
    window_->SetCursor(cursor);
}

void ODMApp::OnAddConsoleMessage(ultralight::View*,
                                 const ultralight::ConsoleMessage& msg) {
    // Opt-in (ODM_CONSOLE_LOG=1) so the release build never touches the disk
    // for UI logging.
    static const bool enabled = [] {
#if defined(_WIN32)
        char buf[8] = {};
        DWORD n = GetEnvironmentVariableA("ODM_CONSOLE_LOG", buf, sizeof(buf));
        return n > 0 && buf[0] == '1';
#else
        const char* v = std::getenv("ODM_CONSOLE_LOG");
        return v && v[0] == '1';
#endif
    }();
    if (!enabled) return;

    static std::ofstream log("odm-console.log", std::ios::app);
    if (!log) return;
    ultralight::String8 text = msg.message().utf8();
    log.write(text.data(), static_cast<std::streamsize>(text.length()));
    log << '\n';
    log.flush();
}

void ODMApp::OnUpdate() {
#if defined(_WIN32)
    // AppCore's run loop uses PeekMessage with a filter range that excludes
    // WM_CLOSE (0x0010). The title-bar (X) works because it sends
    // WM_SYSCOMMAND/SC_CLOSE (0x0112) which DefWindowProc translates to
    // WM_CLOSE via SendMessage (synchronous, reaches our WNDPROC directly).
    // But the taskbar thumbnail close button posts WM_CLOSE directly to the
    // queue, where it gets stuck forever because AppCore never retrieves it.
    // Poll for it here on every update tick and handle it ourselves.
    if (g_main_hwnd && !g_real_quit) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, WM_CLOSE, WM_CLOSE, PM_REMOVE)) {
            if (msg.hwnd == g_main_hwnd)
                ShowWindow(g_main_hwnd, SW_HIDE);
            else
                PostMessageW(msg.hwnd, WM_CLOSE, 0, 0);
        }
    }
#endif
    // Run any native tasks queued by other threads (e.g. the bridge listener).
    // These run before the JS flush because they typically enqueue JS.
    {
        std::queue<std::function<void()>> tasks;
        {
            std::lock_guard<std::mutex> lk(mail_->mtx);
            tasks.swap(mail_->tasks);
        }
        while (!tasks.empty()) {
            tasks.front()();
            tasks.pop();
        }
    }

    // Drain any pending JS that worker threads queued. Coalesce redundant
    // intermediate UI.onProgress calls accumulated within the same frame and
    // evaluate the batch in a single EvaluateScript call.
    std::queue<std::string> local;
    {
        std::lock_guard<std::mutex> lk(mail_->mtx);
        local.swap(mail_->js);
    }
    if (!overlay_ || !overlay_->view() || local.empty()) return;
    // Coalesce UI.onProgress calls per download id across each contiguous run
    // of progress ticks so interleaved updates from simultaneous downloads do
    // not defeat deduplication, while preserving strict order around events
    // like UI.onComplete / UI.onPath.
    auto progress_key = [](const std::string& s) -> std::string {
        if (s.rfind("UI.onProgress('", 0) != 0) return {};
        const size_t comma = s.find("',");
        return comma == std::string::npos ? std::string() : s.substr(0, comma + 2);
    };
    std::vector<std::string> items;
    items.reserve(local.size());
    while (!local.empty()) {
        items.push_back(std::move(local.front()));
        local.pop();
    }
    std::vector<bool> keep(items.size(), true);
    for (size_t i = 0; i < items.size(); ) {
        if (progress_key(items[i]).empty()) { ++i; continue; }
        size_t j = i;
        while (j < items.size() && !progress_key(items[j]).empty()) ++j;
        std::map<std::string, size_t> last_idx;
        for (size_t k = i; k < j; ++k) {
            const std::string key = progress_key(items[k]);
            auto it = last_idx.find(key);
            if (it != last_idx.end()) keep[it->second] = false;
            last_idx[key] = k;
        }
        i = j;
    }
    std::string batch;
    for (size_t i = 0; i < items.size(); ++i) {
        if (!keep[i]) continue;
        if (!batch.empty()) batch += '\n';
        batch += items[i];
    }
    if (!batch.empty()) {
        overlay_->view()->EvaluateScript(ultralight::String(batch.c_str()));
    }
}

void ODMApp::OnDOMReady(ultralight::View* caller,
                        uint64_t /*frame_id*/,
                        bool /*is_main_frame*/,
                        const ultralight::String& /*url*/) {
    using namespace ultralight;

    js_ctx_ = caller->LockJSContext();
    SetJSContext(js_ctx_->ctx());

    JSObject global = JSGlobalObject();

    global["StartDownload"] =
        BindJSCallback(&ODMApp::JS_StartDownload);
    global["StopDownload"] =
        BindJSCallback(&ODMApp::JS_StopDownload);
    global["ApplySettings"] =
        BindJSCallback(&ODMApp::JS_ApplySettings);
    global["PickSavePath"] =
        BindJSCallbackWithRetval(&ODMApp::JS_PickSavePath);
    global["PickFolder"] =
        BindJSCallbackWithRetval(&ODMApp::JS_PickFolder);
    global["GetDiskSpace"] =
        BindJSCallbackWithRetval(&ODMApp::JS_GetDiskSpace);
    global["OpenFile"] =
        BindJSCallbackWithRetval(&ODMApp::JS_OpenFile);
    global["OpenWith"] =
        BindJSCallbackWithRetval(&ODMApp::JS_OpenWith);
    global["OpenFolder"] =
        BindJSCallbackWithRetval(&ODMApp::JS_OpenFolder);
    global["FileExists"] =
        BindJSCallbackWithRetval(&ODMApp::JS_FileExists);
    global["OpenDownloadsFolder"] =
        BindJSCallbackWithRetval(&ODMApp::JS_OpenDownloadsFolder);
    global["DeleteFile"] =
        BindJSCallbackWithRetval(&ODMApp::JS_DeleteFile);
    global["DeletePartial"] =
        BindJSCallbackWithRetval(&ODMApp::JS_DeletePartial);
    global["RequestMediaInfo"] =
        BindJSCallback(&ODMApp::JS_RequestMediaInfo);
    global["ProbeUrl"] =
        BindJSCallback(&ODMApp::JS_ProbeUrl);
    global["GetPartInfo"] =
        BindJSCallbackWithRetval(&ODMApp::JS_GetPartInfo);
    global["VerifyChecksum"] =
        BindJSCallback(&ODMApp::JS_VerifyChecksum);
    global["ScanFile"] =
        BindJSCallback(&ODMApp::JS_ScanFile);
    global["StartFileDrag"] =
        BindJSCallbackWithRetval(&ODMApp::JS_StartFileDrag);
    global["ReadClipboardText"] =
        BindJSCallbackWithRetval(&ODMApp::JS_ReadClipboardText);
    global["PickTextFile"] =
        BindJSCallbackWithRetval(&ODMApp::JS_PickTextFile);
    global["MoveRenameFile"] =
        BindJSCallbackWithRetval(&ODMApp::JS_MoveRenameFile);
    global["NotifyComplete"] =
        BindJSCallback(&ODMApp::JS_NotifyComplete);
    global["OpenReleasesPage"] =
        BindJSCallbackWithRetval(&ODMApp::JS_OpenReleasesPage);
    global["InstallUpdate"] =
        BindJSCallbackWithRetval(&ODMApp::JS_InstallUpdate);

    // The UI script has already run; ask it to refresh the disk widget now
    // that the native bridge is available.
    PostJS("if (typeof updateDiskWidget === 'function') updateDiskWidget();");

    // An update check that finished before the page did has its answer waiting
    // here.
    updates::ReleaseInfo pending;
    {
        std::lock_guard<std::mutex> lk(update_slot_->mtx);
        pending = update_slot_->info;
    }
    if (!pending.version.empty()) {
        std::ostringstream js;
        js << "if (window.UI && UI.onUpdateAvailable) UI.onUpdateAvailable('"
           << EscapeJS(pending.version) << "', "
           << (!pending.download_url.empty() ? "true" : "false") << ");";
        PostJS(js.str());
    }
}

// --- JavaScript entry points ----------------------------------------------

void ODMApp::UpdateActiveSpeedLimits() {
    size_t active = 0;
    for (const auto& kv : jobs_) {
        if (kv.second->IsRunning()) ++active;
    }
    const uint64_t per_job = (speed_limit_ > 0 && active > 0)
        ? std::max<uint64_t>(speed_limit_ / active, 4096)
        : speed_limit_;
    for (const auto& kv : jobs_) {
        const auto& s = kv.second;
        if (s->downloader) s->downloader->SetSpeedLimit(per_job);
        if (s->hls)        s->hls->SetSpeedLimit(per_job);
        if (s->dash)       s->dash->SetSpeedLimit(per_job);
        if (s->ytdlp)      s->ytdlp->SetSpeedLimit(per_job);
    }
}

void ODMApp::JS_StartDownload(const ultralight::JSObject&,
                              const ultralight::JSArgs& args) {
    if (args.size() < 1 || !args[0].IsString()) {
        PostJS("UI.onStatus('Please paste a download link first.');");
        return;
    }

    std::string url = ToStdStr(args[0].ToString());
    std::string out_path;
    if (args.size() >= 2 && args[1].IsString()) {
        out_path = ToStdStr(args[1].ToString());
    }
    // args[2] is the UI's download id, echoed back in progress/complete events
    // so the frontend can route them to the exact row (never by status).
    std::string id;
    if (args.size() >= 3 && args[2].IsString())
        id = ToStdStr(args[2].ToString());

    // Reap any finished slots from earlier runs before starting a new one.
    for (auto it = jobs_.begin(); it != jobs_.end(); ) {
        if (it->first != id && !it->second->IsRunning()) {
            it->second->WaitForCompletion();
            it = jobs_.erase(it);
        } else {
            ++it;
        }
    }

    // If this exact id has a prior slot (e.g. a paused job being resumed while
    // its worker threads are still winding down), silence its stale callbacks
    // and wait for its file handles and sidecar to close before reopening.
    if (auto existing = jobs_.find(id); existing != jobs_.end()) {
        existing->second->suppress_callbacks.store(true);
        existing->second->Stop();
        existing->second->WaitForCompletion();
        jobs_.erase(existing);
    }

    // args[3] (optional) is a one-shot request-context JSON captured by the
    // browser extension: {filename?, referrer?, cookies?, userAgent?,
    // headers?{...}}. It applies only to this Start.
    RequestContext req_ctx;
    std::string suggested_name;
    std::string job_type;
    std::string audio_url;
    int max_height = 0;   // YouTube quality menu; 0 = best available
    if (args.size() >= 4 && args[3].IsString()) {
        std::string ctx_json = ToStdStr(args[3].ToString());
        std::map<std::string, std::string> m;
        if (!ctx_json.empty() && ParseSimpleJson(ctx_json, m)) {
            req_ctx.referrer   = m["referrer"];
            req_ctx.cookies    = m["cookies"];
            req_ctx.cookie_jar = m["cookieJar"];
            req_ctx.user_agent = m["userAgent"];
            job_type = m["type"];
            audio_url = m["audioUrl"];   // paired DASH: the audio rung
            if (!m["height"].empty()) max_height = std::atoi(m["height"].c_str());
            // The last gate before curl. The bridge already filters what it
            // accepts, but a context can also come straight from the page
            // (localStorage, the Add-Download modal), and this is the only
            // place both routes pass through.
            for (const auto& kv : m) {
                if (kv.first.rfind("headers.", 0) != 0) continue;
                const std::string hname = kv.first.substr(8);
                if (HeaderPairSafe(hname, kv.second))
                    req_ctx.extra_headers.push_back(hname + ": " + kv.second);
            }
            // Only when the browser actually suggested one: SanitizeForPath
            // answers "download.bin" for an empty string, which would turn
            // "no name was supplied" into a name that then beats every better
            // source we have (a YouTube title, say) and lands a video on disk
            // as download.bin — with an extension no muxer can write.
            if (!m["filename"].empty())
                suggested_name = Downloader::SanitizeForPath(m["filename"]);
        }
    }

    auto slot = std::make_shared<JobSlot>();
    slot->id = id;
    jobs_[id] = slot;

    // A watch page is not a file: there is nothing to name, size or fetch
    // until yt-dlp has told us what the page actually holds. That answer
    // comes back on a worker thread and re-enters at BeginDownload.
    if (job_type == "ytdlp" ||
        (job_type.empty() && ytdlp::IsSupportedUrl(url))) {
        StartYouTubeDownload(slot, url, out_path, id, suggested_name, max_height);
        return;
    }

    auto is_mpd_url = [](const std::string& u) {
        size_t q = u.find_first_of("?#");
        std::string p = q == std::string::npos ? u : u.substr(0, q);
        if (p.size() < 4) return false;
        std::string tail = p.substr(p.size() - 4);
        std::transform(tail.begin(), tail.end(), tail.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return tail == ".mpd";
    };
    if (job_type == "mpd" || (job_type.empty() && is_mpd_url(url))) {
        StartMpdDownload(slot, url, out_path, id, std::move(req_ctx), suggested_name);
        return;
    }

    BeginDownload(std::move(slot), std::move(url), std::move(out_path),
                  std::move(id), std::move(req_ctx), std::move(suggested_name),
                  std::move(job_type), std::move(audio_url), max_height);
}

void ODMApp::BeginDownload(std::shared_ptr<JobSlot> slot,
                           std::string url, std::string out_path,
                           std::string id, RequestContext req_ctx,
                           std::string suggested_name, std::string job_type,
                           std::string audio_url, int max_height,
                           std::string resume_key) {
    if (!slot || slot->suppress_callbacks.load()) return;

    // Derive a safe filename from the URL (used when the caller gave no path,
    // or only a directory). A browser-suggested filename wins when present.
    auto name_from_url = [&url]() -> std::string {
        size_t slash = url.find_last_of('/');
        std::string name = (slash != std::string::npos)
                               ? url.substr(slash + 1)
                               : "download.bin";
        size_t q = name.find_first_of("?#");
        if (q != std::string::npos) name = name.substr(0, q);
        name = Downloader::SanitizeForPath(name);
        return name.empty() ? std::string("download.bin") : name;
    };
    const std::string derived_name =
        suggested_name.empty() ? name_from_url() : suggested_name;

    auto apply_category_dir = [&](fs::path base_dir) -> fs::path {
        if (!categorize_folders_) return base_dir;
        const std::string sub = CategorySubfolderFor(derived_name, job_type);
        if (sub.empty()) return base_dir;
        // Avoid double-nesting (e.g. .../Videos/Videos) when the configured
        // folder is already named after this category.
        std::string tail = base_dir.filename().u8string();
        if (tail.empty()) tail = base_dir.parent_path().filename().u8string();
        std::string tail_low = tail, sub_low = sub;
        std::transform(tail_low.begin(), tail_low.end(), tail_low.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        std::transform(sub_low.begin(), sub_low.end(), sub_low.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (tail_low == sub_low) return base_dir;
        return base_dir / fs::u8path(sub);
    };

    std::error_code ec;
    if (out_path.empty()) {
        // Default to <OS Downloads>/DownloadManager[/<Category>]/<name>. The
        // folder is created below via create_directories. If the OS Downloads
        // folder itself is unavailable we bail out with a clear error instead
        // of silently writing to some arbitrary fallback location.
        std::string dl_folder = GetDownloadsFolder();
        if (dl_folder.empty()) {
            PostJS("UI.onStatus('Could not resolve the OS Downloads folder.');");
            return;
        }
        fs::path base_dir = apply_category_dir(fs::u8path(dl_folder) / "DownloadManager");
        out_path = (base_dir / fs::u8path(derived_name)).u8string();
    } else {
        // Directory intent must NOT depend on the disk state alone: a
        // deleted custom folder (Options) previously failed is_directory()
        // and the folder PATH was silently used as the output FILE name —
        // every download then overwrote one extension-less file. The UI now
        // marks folder paths with a trailing separator, so treat "existing
        // directory OR trailing separator" as a folder and recreate it.
        const char back = out_path.back();
        if (fs::is_directory(fs::u8path(out_path), ec) || back == '\\' || back == '/') {
            fs::path base_dir = apply_category_dir(fs::u8path(out_path));
            out_path = (base_dir / fs::u8path(derived_name)).u8string();
        }
    }
    // Ensure the destination directory exists so CreateFile can't fail with
    // "Cannot open output file" for a not-yet-created parent folder.
    fs::create_directories(fs::u8path(out_path).parent_path(), ec);

    // Never silently overwrite a finished file OR another active job's target
    // with the same name: fresh jobs get "name (1).ext"; resume sidecars keep
    // the original path.
    {
        auto taken_by_other = [&](const std::string& cand) {
            std::string low = cand;
            std::transform(low.begin(), low.end(), low.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            for (const auto& kv : jobs_) {
                if (kv.first == id || kv.second->out_path.empty()) continue;
                std::string other = kv.second->out_path;
                std::transform(other.begin(), other.end(), other.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (other == low) return true;
            }
            return false;
        };

        out_path = UniquifyPath(out_path);
        if (taken_by_other(out_path)) {
            const fs::path p = fs::u8path(out_path);
            const std::string stem = p.stem().u8string();
            const std::string ext  = p.extension().u8string();
            const fs::path    dir  = p.parent_path();
            for (int i = 1; i < 1000; ++i) {
                std::string cand = UniquifyPath(
                    (dir / fs::u8path(stem + " (" + std::to_string(i) + ")" + ext)).u8string());
                if (!taken_by_other(cand)) {
                    out_path = std::move(cand);
                    break;
                }
            }
        }
        slot->out_path = out_path;

        // Told unconditionally, not only when the name had to be uniquified:
        // a YouTube row is created before anything about the file is known
        // (the URL's basename is "watch"), so this is the moment the list
        // learns the real name the video is being saved under.
        std::ostringstream js;
        js << "if (window.UI && UI.onPath) UI.onPath('" << EscapeJS(id)
           << "', '" << EscapeJS(out_path) << "');";
        PostJS(js.str());
    }

    PostJS("UI.onStatus('Connecting to server...');");
    {
        std::ostringstream js;
        js << "UI.onProgress('" << EscapeJS(id) << "', 0, '0 B', '0 B', 0, '', 0, 0, 0);";
        PostJS(js.str());
    }

    // Callbacks capture a weak_ptr to the slot so the worker thread never owns
    // a strong reference that could drop to zero on its own stack.
    std::weak_ptr<JobSlot> wslot = slot;
    auto on_prog = [this, wslot](const ProgressInfo& p) {
        auto s = wslot.lock();
        if (!s || s->suppress_callbacks.load()) return;
        OnProgress(p);
    };
    auto on_path = [mail = mail_, wslot](const std::string& jid,
                                         const std::string& path) {
        mail->PostTask([mail, wslot, jid, path] {
            auto s = wslot.lock();
            if (!s || s->suppress_callbacks.load()) return;
            s->out_path = path;
            std::ostringstream js;
            js << "if (window.UI && UI.onPath) UI.onPath('"
               << EscapeJS(jid) << "', '" << EscapeJS(path) << "');";
            mail->PostJS(js.str());
        });
    };
    auto on_done = [this, mail = mail_, wslot](const DownloadResult& r) {
        mail->PostTask([this, wslot, r] {
            auto s = wslot.lock();
            if (!s || s->suppress_callbacks.load()) return;
            OnComplete(r);
            s->WaitForCompletion();
            auto it = jobs_.find(s->id);
            if (it != jobs_.end() && it->second == s) {
                jobs_.erase(it);
            }
            UpdateActiveSpeedLimits();
        });
    };

    // Route by job type: each job gets its own engine instance.
    if (job_type == "hls") {
        slot->hls = std::make_unique<HlsDownloader>();
        slot->hls->SetPartCount(std::min(part_count_, 8));
        slot->hls->SetProgressCallback(on_prog);
        slot->hls->SetPathResolvedCallback(on_path);
        slot->hls->SetCompletionCallback(on_done);
        slot->hls->Start(url, out_path, id, req_ctx);
    } else if (job_type == "dash") {
        slot->dash = std::make_unique<DashDownloader>();
        slot->dash->SetPartCount(part_count_);
        slot->dash->SetProgressCallback(on_prog);
        slot->dash->SetPathResolvedCallback(on_path);
        slot->dash->SetCompletionCallback(on_done);
        slot->dash->Start(url, audio_url, out_path, id, req_ctx, resume_key);
    } else if (job_type == "ytdlp-direct") {
        slot->ytdlp = std::make_unique<YtDlpDownloader>();
        slot->ytdlp->SetMaxHeight(max_height);
        slot->ytdlp->SetProgressCallback(on_prog);
        slot->ytdlp->SetPathResolvedCallback(on_path);
        slot->ytdlp->SetCompletionCallback(on_done);
        slot->ytdlp->Start(url, out_path, id);
    } else {
        slot->downloader = std::make_unique<Downloader>();
        slot->downloader->SetPartCount(part_count_);
        slot->downloader->SetMultiSegmentThreshold(threshold_);
        slot->downloader->SetProgressCallback(on_prog);
        slot->downloader->SetPathResolvedCallback(on_path);
        slot->downloader->SetCompletionCallback(on_done);
        slot->downloader->Start(url, out_path, id, req_ctx, resume_key);
    }
    UpdateActiveSpeedLimits();
}

void ODMApp::StartYouTubeDownload(std::shared_ptr<JobSlot> slot,
                                  const std::string& page_url,
                                  const std::string& out_path,
                                  const std::string& id,
                                  const std::string& suggested_name,
                                  int max_height) {
    if (!ytdlp::Available()) {
        PostJS("UI.onStatus('YouTube support needs yt-dlp.exe next to ODM.exe.');");
        std::ostringstream js;
        js << "if (window.UI && UI.onComplete) UI.onComplete('" << EscapeJS(id)
           << "', 'error', '', 'yt-dlp.exe is missing from the ODM folder.');";
        PostJS(js.str());
        jobs_.erase(id);
        return;
    }

    PostJS("UI.onStatus('Reading the video page...');");

    // A Vimeo watch page reaches yt-dlp only through its player URL (the API
    // path yt-dlp would take for it authenticates with a revoked OAuth client
    // and dies with a 401). Normalize once here, so the resolve below, the
    // ytdlp-direct fallback and the resume key all agree on the one form.
    const std::string page = ytdlp::NormalizePageUrl(page_url);

    // Resolving spawns yt-dlp and can take seconds; the mailbox (not `this`)
    // is what the worker carries, so closing the window mid-resolve simply
    // drops the result. The cancel flag travels on the job's own slot so
    // stopping this job aborts only its own yt-dlp process.
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    slot->resolve_cancel = cancel;
    std::weak_ptr<JobSlot> wslot = slot;
    std::thread([this, mail = mail_, wslot, cancel, page,
                 out_path, id, suggested_name, max_height] {
        ytdlp::MediaInfo info;
        const bool ok = ytdlp::Resolve(page, &info, max_height, cancel.get());

        // Everything below touches the engines and the UI, both of which are
        // main-thread only. `this` is safe to capture here because the task
        // only ever runs from OnUpdate, and a closed mailbox never hands it
        // out at all.
        mail->PostTask([this, wslot, cancel, page, out_path, id, suggested_name,
                        info, ok, max_height] {
            auto s = wslot.lock();
            if (!s || s->suppress_callbacks.load()) return;
            if (s->resolve_cancel == cancel) s->resolve_cancel.reset();
            if (cancel->load()) {
                // The user pressed Stop while the page was being read. Starting
                // the download now is the one thing they asked us not to do.
                std::ostringstream js;
                js << "if (window.UI && UI.onComplete) UI.onComplete('"
                   << EscapeJS(id) << "', 'stopped', '', '');";
                PostJS(js.str());
                auto it = jobs_.find(id);
                if (it != jobs_.end() && it->second == s) jobs_.erase(it);
                return;
            }
            // The page title is the only sensible file name here; the URL
            // basename is "watch". A name the extension supplied still wins.
            std::string name = suggested_name;
            if (name.empty() && !info.title.empty())
                name = Downloader::SanitizeForPath(info.title);
            if (name.empty()) name = "youtube-video";
            // The extension is not cosmetic here: the two tracks are joined by
            // libavformat, which picks the output container from it. A name
            // ending in anything else (or nothing) fails the mux after both
            // tracks have already been downloaded.
            const std::string ext = "." + (info.ext.empty() ? "mp4" : info.ext);
            if (name.size() < ext.size() ||
                name.compare(name.size() - ext.size(), ext.size(), ext) != 0)
                name += ext;

            if (!ok && !info.identified) {
                // yt-dlp could not even tell what video this is (a feed URL, a
                // private or removed video, no network). Handing the job to
                // the fallback engine here would download SOMETHING and call
                // it a success — report the reason instead.
                std::ostringstream js;
                js << "if (window.UI && UI.onComplete) UI.onComplete('"
                   << EscapeJS(id) << "', 'error', '', '"
                   << EscapeJS(info.error.empty()
                                   ? "Could not read this video."
                                   : info.error) << "');";
                PostJS(js.str());
                auto it = jobs_.find(id);
                if (it != jobs_.end() && it->second == s) jobs_.erase(it);
                return;
            }
            if (!ok || info.video_url.empty()) {
                // The video is real but has no plain Range-capable URL: hand
                // the whole job to yt-dlp instead of failing.
                BeginDownload(s, page, out_path, id, RequestContext{}, name,
                              "ytdlp-direct", "", max_height);
                return;
            }
            // The normal case: two ordinary https tracks, downloaded by the
            // multi-segment engine and muxed by us — same as any DASH job.
            RequestContext ctx;
            // A plausible Referer for the CDN the tracks come from: the
            // site's own origin. (Hardcoding YouTube's here dressed every
            // Vimeo track request in the wrong site's clothes.)
            {
                const size_t scheme = page.find("://");
                const size_t slash = scheme == std::string::npos
                    ? std::string::npos : page.find('/', scheme + 3);
                ctx.referrer = page.substr(0, slash) + "/";
            }
            // The watch page is the resume key: the rung URLs below are
            // signed and expire, so a later Resume re-resolves this same
            // video into DIFFERENT urls. Hashing those would reject the
            // sidecar every time and restart a paused video from zero.
            BeginDownload(s, info.video_url, out_path, id, ctx, name,
                          info.audio_url.empty() ? "" : "dash",
                          info.audio_url, max_height, page);
        });
    }).detach();
}

void ODMApp::StartMpdDownload(std::shared_ptr<JobSlot> slot,
                              const std::string& mpd_url,
                              const std::string& out_path,
                              const std::string& id,
                              RequestContext req_ctx,
                              const std::string& suggested_name) {
    PostJS("UI.onStatus('Reading DASH manifest...');");

    auto cancel = std::make_shared<std::atomic<bool>>(false);
    slot->resolve_cancel = cancel;
    std::weak_ptr<JobSlot> wslot = slot;

    std::thread([this, mail = mail_, wslot, cancel, mpd_url,
                 out_path, id, req_ctx, suggested_name] {
        std::string xml, final_url, fetch_err;
        const bool fetched = mpd::FetchManifest(
            mpd_url, req_ctx, cancel.get(), &xml, &final_url, &fetch_err);
        mpd::ParseResult parsed;
        if (fetched) {
            parsed = mpd::Parse(xml, final_url);
        } else {
            parsed.error = fetch_err;
        }

        mail->PostTask([this, wslot, cancel, mpd_url, out_path, id, req_ctx,
                        suggested_name, fetched, parsed = std::move(parsed)]() mutable {
            auto s = wslot.lock();
            if (!s || s->suppress_callbacks.load()) return;
            if (s->resolve_cancel == cancel) s->resolve_cancel.reset();
            if (cancel->load()) {
                std::ostringstream js;
                js << "if (window.UI && UI.onComplete) UI.onComplete('"
                   << EscapeJS(id) << "', 'stopped', '', '');";
                PostJS(js.str());
                auto it = jobs_.find(id);
                if (it != jobs_.end() && it->second == s) jobs_.erase(it);
                return;
            }

            // Pick a clean video filename (never leave ".mpd" on the output).
            std::string name = suggested_name;
            if (name.empty()) {
                size_t slash = mpd_url.find_last_of('/');
                name = (slash != std::string::npos) ? mpd_url.substr(slash + 1) : "video";
                size_t q = name.find_first_of("?#");
                if (q != std::string::npos) name = name.substr(0, q);
                name = Downloader::SanitizeForPath(name);
            }
            if (name.size() >= 4) {
                std::string tail = name.substr(name.size() - 4);
                std::transform(tail.begin(), tail.end(), tail.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (tail == ".mpd") name.resize(name.size() - 4);
            }
            if (name.empty()) name = "video";

            const bool webm_only = parsed.ok &&
                parsed.video.mime.find("webm") != std::string::npos &&
                (!parsed.has_audio || parsed.audio.mime.find("webm") != std::string::npos);
            const std::string want_ext = webm_only ? ".webm" : ".mp4";
            if (name.size() < want_ext.size() ||
                _stricmp(name.c_str() + name.size() - want_ext.size(), want_ext.c_str()) != 0) {
                name += want_ext;
            }

            if (parsed.is_drm || parsed.is_live) {
                std::ostringstream js;
                js << "if (window.UI && UI.onComplete) UI.onComplete('"
                   << EscapeJS(id) << "', 'error', '', '"
                   << EscapeJS(parsed.error) << "');";
                PostJS(js.str());
                auto it = jobs_.find(id);
                if (it != jobs_.end() && it->second == s) jobs_.erase(it);
                return;
            }

            if (!fetched || !parsed.ok) {
                // Exotic/multi-period manifest (or server quirk): fall back to
                // yt-dlp when bundled so the download still succeeds.
                if (parsed.unsupported && ytdlp::Available()) {
                    BeginDownload(s, mpd_url, out_path, id, req_ctx, name,
                                  "ytdlp-direct", "", 0);
                    return;
                }
                std::ostringstream js;
                js << "if (window.UI && UI.onComplete) UI.onComplete('"
                   << EscapeJS(id) << "', 'error', '', '"
                   << EscapeJS(parsed.error.empty()
                                   ? "Failed to parse DASH manifest."
                                   : parsed.error) << "');";
                PostJS(js.str());
                auto it = jobs_.find(id);
                if (it != jobs_.end() && it->second == s) jobs_.erase(it);
                return;
            }

            // On-Demand single-file DASH (BaseURL / SegmentBase): hand off to
            // DashDownloader so each track gets full multi-segment HTTP speed.
            if (parsed.video.whole_file &&
                (!parsed.has_audio || parsed.audio.whole_file)) {
                BeginDownload(s, parsed.video.whole_url, out_path, id, req_ctx, name,
                              parsed.has_audio ? "dash" : "",
                              parsed.has_audio ? parsed.audio.whole_url : "",
                              0, mpd_url);
                return;
            }

            // Segmented DASH (SegmentTemplate / SegmentList): reuse HlsDownloader's
            // parallel segment workers, resume sidecar, and lossless Muxer.
            std::string target = out_path;
            std::error_code ec;
            if (target.empty()) {
                std::string dl_folder = GetDownloadsFolder();
                if (dl_folder.empty()) {
                    PostJS("UI.onStatus('Could not resolve the OS Downloads folder.');");
                    auto it = jobs_.find(id);
                    if (it != jobs_.end() && it->second == s) jobs_.erase(it);
                    return;
                }
                target = (fs::u8path(dl_folder) / "DownloadManager" / fs::u8path(name)).u8string();
            } else {
                const char back = target.back();
                if (fs::is_directory(fs::u8path(target), ec) || back == '\\' || back == '/')
                    target = (fs::u8path(target) / fs::u8path(name)).u8string();
            }
            fs::create_directories(fs::u8path(target).parent_path(), ec);
            target = UniquifyPath(target);
            s->out_path = target;

            {
                std::ostringstream js;
                js << "if (window.UI && UI.onPath) UI.onPath('" << EscapeJS(id)
                   << "', '" << EscapeJS(target) << "');";
                PostJS(js.str());
            }
            PostJS("UI.onStatus('Downloading DASH stream...');");

            auto to_spec = [&](const mpd::Track& tr, const std::string& suffix) {
                HlsDownloader::TrackSpec spec;
                spec.identity_url = mpd_url + "#" + suffix + ":" + tr.id;
                spec.is_fmp4 = true;
                if (tr.whole_file) {
                    HlsDownloader::Segment seg;
                    seg.url = tr.whole_url;
                    spec.segments.push_back(std::move(seg));
                } else {
                    spec.init_url = tr.init_url;
                    spec.init_off = tr.init_offset;
                    spec.init_len = tr.init_length;
                    spec.init_ranged = tr.init_ranged;
                    spec.segments.reserve(tr.segments.size());
                    for (size_t i = 0; i < tr.segments.size(); ++i) {
                        HlsDownloader::Segment seg;
                        seg.url = tr.segments[i].url;
                        seg.seq = i;
                        seg.ranged = tr.segments[i].ranged;
                        seg.off = tr.segments[i].byte_offset;
                        seg.len = tr.segments[i].byte_length;
                        spec.segments.push_back(std::move(seg));
                    }
                }
                return spec;
            };

            HlsDownloader::TrackSpec vspec = to_spec(parsed.video, "v");
            HlsDownloader::TrackSpec aspec =
                parsed.has_audio ? to_spec(parsed.audio, "a") : HlsDownloader::TrackSpec{};

            auto on_prog = [this, wslot](const ProgressInfo& p) {
                auto locked = wslot.lock();
                if (!locked || locked->suppress_callbacks.load()) return;
                OnProgress(p);
            };
            auto on_path = [mail = mail_, wslot](const std::string& jid,
                                                 const std::string& path) {
                mail->PostTask([mail, wslot, jid, path] {
                    auto locked = wslot.lock();
                    if (!locked || locked->suppress_callbacks.load()) return;
                    locked->out_path = path;
                    std::ostringstream js;
                    js << "if (window.UI && UI.onPath) UI.onPath('"
                       << EscapeJS(jid) << "', '" << EscapeJS(path) << "');";
                    mail->PostJS(js.str());
                });
            };
            auto on_done = [this, mail = mail_, wslot](const DownloadResult& r) {
                mail->PostTask([this, wslot, r] {
                    auto locked = wslot.lock();
                    if (!locked || locked->suppress_callbacks.load()) return;
                    OnComplete(r);
                    locked->WaitForCompletion();
                    auto it = jobs_.find(locked->id);
                    if (it != jobs_.end() && it->second == locked)
                        jobs_.erase(it);
                    UpdateActiveSpeedLimits();
                });
            };

            s->hls = std::make_unique<HlsDownloader>();
            s->hls->SetPartCount(std::min(part_count_, 8));
            s->hls->SetProgressCallback(on_prog);
            s->hls->SetPathResolvedCallback(on_path);
            s->hls->SetCompletionCallback(on_done);
            s->hls->StartPreParsed(mpd_url, std::move(vspec), std::move(aspec),
                                   target, id, req_ctx);
            UpdateActiveSpeedLimits();
        });
    }).detach();
}

void ODMApp::JS_StopDownload(const ultralight::JSObject&,
                             const ultralight::JSArgs& args) {
    // args[0] (optional): download id for per-job pause/stop. When omitted or
    // empty, stops every running download ("Stop All").
    std::string id;
    if (args.size() >= 1 && args[0].IsString())
        id = ToStdStr(args[0].ToString());

    if (!id.empty()) {
        auto it = jobs_.find(id);
        if (it == jobs_.end() || !it->second->IsRunning()) return;
        PostJS("UI.onStatus('Download paused.');");
        it->second->Stop();
        return;
    }

    bool any_running = false;
    for (const auto& kv : jobs_) {
        if (kv.second->IsRunning()) {
            any_running = true;
            kv.second->Stop();
        }
    }
    if (!any_running) {
        PostJS("UI.onStatus('No active download to stop.');");
        return;
    }
    PostJS("UI.onStatus('Stopping all downloads...');");
}

void ODMApp::JS_ApplySettings(const ultralight::JSObject&,
                              const ultralight::JSArgs& args) {
    if (args.size() >= 1 && args[0].IsNumber())
        part_count_ = std::clamp(static_cast<int>(args[0].ToNumber()), 1, 16);
    if (args.size() >= 2 && args[1].IsNumber())
        threshold_ = static_cast<uint64_t>(args[1].ToNumber());
    if (args.size() >= 3 && args[2].IsNumber())
        speed_limit_ = static_cast<uint64_t>(args[2].ToNumber());

    for (const auto& kv : jobs_) {
        const auto& s = kv.second;
        if (s->downloader) {
            s->downloader->SetPartCount(part_count_);
            s->downloader->SetMultiSegmentThreshold(threshold_);
        }
        if (s->hls)  s->hls->SetPartCount(std::min(part_count_, 8));
        if (s->dash) s->dash->SetPartCount(part_count_);
    }
    UpdateActiveSpeedLimits();
    // args[3] (downloadPath) is stored in localStorage on the JS side.
#if defined(_WIN32)
    if (args.size() >= 5 && args[4].IsBoolean())
        SetStartWithWindows(args[4].ToBoolean());
#endif
    if (args.size() >= 6 && args[5].IsBoolean())
        categorize_folders_ = args[5].ToBoolean();
}

ultralight::JSValue
ODMApp::JS_PickSavePath(const ultralight::JSObject&,
                        const ultralight::JSArgs& args) {
    std::string file_name = "download.bin";
    if (args.size() >= 1 && args[0].IsString())
        file_name = ToStdStr(args[0].ToString());

    std::string chosen = NativeSaveDialog(file_name);
    return ultralight::JSValue(chosen.c_str());
}

// Native folder-selection dialog (Windows only).
static std::string NativeFolderDialog() {
#if defined(_WIN32)
    BROWSEINFOW bi = {0};
    bi.lpszTitle = L"Select a download folder";
    bi.ulFlags   = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    LPITEMIDLIST pidl = SHBrowseForFolderW(&bi);
    std::string result;
    if (pidl) {
        wchar_t path[MAX_PATH] = {0};
        if (SHGetPathFromIDListW(pidl, path)) result = WideToUtf8(path);
        IMalloc* im = nullptr;
        if (SUCCEEDED(SHGetMalloc(&im))) {
            im->Free(pidl);
            im->Release();
        }
    }
    return result;
#else
    return std::string();
#endif
}

ultralight::JSValue
ODMApp::JS_PickFolder(const ultralight::JSObject&,
                      const ultralight::JSArgs&) {
    std::string chosen = NativeFolderDialog();
    return ultralight::JSValue(chosen.c_str());
}

ultralight::JSValue
ODMApp::JS_GetDiskSpace(const ultralight::JSObject&,
                        const ultralight::JSArgs& args) {
    // Honor the user's configured download folder when supplied, else fall back
    // to the OS Downloads folder.
    std::string dl_folder;
    if (args.size() >= 1 && args[0].IsString())
        dl_folder = ToStdStr(args[0].ToString());
    if (dl_folder.empty()) dl_folder = GetDownloadsFolder();
    if (dl_folder.empty()) dl_folder = (fs::current_path() / "downloads").u8string();

    // Get the drive root from the path (e.g. "C:\").
    fs::path root = fs::u8path(dl_folder).root_path();
    if (root.empty()) root = "C:\\";

    std::error_code ec;
    auto info = fs::space(root, ec);
    if (ec) return ultralight::JSValue("{}");

    double total = static_cast<double>(info.capacity);
    double free  = static_cast<double>(info.available);
    double usedPct = total > 0 ? ((total - free) / total) * 100.0 : 0;
    int pctInt = static_cast<int>(usedPct + 0.5);

    std::string driveStr = root.u8string();
    // Strip trailing backslash for display.
    if (!driveStr.empty() && driveStr.back() == '\\') driveStr.pop_back();

    std::ostringstream json;
    json << "{\"pct\":" << pctInt
         << ",\"free\":\"" << HumanSize(free) << "\""
         << ",\"total\":\"" << HumanSize(total) << "\""
         << ",\"drive\":\"" << EscapeJS(driveStr) << "\""
         << ",\"path\":\"" << EscapeJS(dl_folder) << "\""
         << "}";
    return ultralight::JSValue(json.str().c_str());
}

ultralight::JSValue
ODMApp::JS_OpenFile(const ultralight::JSObject&,
                    const ultralight::JSArgs& args) {
    std::string file_path;
    if (args.size() >= 1 && args[0].IsString())
        file_path = ToStdStr(args[0].ToString());
    if (file_path.empty()) {
        PostJS("UI.onStatus('No file selected.');");
        return ultralight::JSValue(false);
    }

    std::error_code ec;
    if (!fs::exists(fs::u8path(file_path), ec)) {
        PostJS("UI.onStatus('File does not exist.');");
        return ultralight::JSValue(false);
    }

#if defined(_WIN32)
    int wlen = MultiByteToWideChar(CP_UTF8, 0, file_path.c_str(), -1, nullptr, 0);
    if (wlen <= 0) {
        PostJS("UI.onStatus('Failed to open file.');");
        return ultralight::JSValue(false);
    }
    std::vector<wchar_t> wpath(static_cast<size_t>(wlen));
    MultiByteToWideChar(CP_UTF8, 0, file_path.c_str(), -1, wpath.data(), wlen);

    HINSTANCE h = ShellExecuteW(nullptr, L"open", wpath.data(), nullptr, nullptr, SW_SHOWNORMAL);
    if (reinterpret_cast<intptr_t>(h) <= 32) {
        PostJS("UI.onStatus('Failed to open file.');");
        return ultralight::JSValue(false);
    }
#else
    (void)0; // POSIX implementation not provided yet.
#endif

    return ultralight::JSValue(true);
}

ultralight::JSValue
ODMApp::JS_OpenWith(const ultralight::JSObject&,
                    const ultralight::JSArgs& args) {
    std::string file_path;
    if (args.size() >= 1 && args[0].IsString())
        file_path = ToStdStr(args[0].ToString());
    if (file_path.empty()) {
        PostJS("UI.onStatus('No file selected.');");
        return ultralight::JSValue(false);
    }

    std::error_code ec;
    if (!fs::exists(fs::u8path(file_path), ec)) {
        PostJS("UI.onStatus('File does not exist.');");
        return ultralight::JSValue(false);
    }

#if defined(_WIN32)
    int wlen = MultiByteToWideChar(CP_UTF8, 0, file_path.c_str(), -1, nullptr, 0);
    if (wlen <= 0) {
        PostJS("UI.onStatus('Failed to open file.');");
        return ultralight::JSValue(false);
    }
    // Same widening dance as JS_OpenFile; the wstring keeps the buffer
    // alive for the worker thread below.
    std::vector<wchar_t> wbuf(static_cast<size_t>(wlen));
    MultiByteToWideChar(CP_UTF8, 0, file_path.c_str(), -1, wbuf.data(), wlen);
    const std::wstring wpath(wbuf.data());

    // SHOpenWithDialog blocks until the user picks an app, and it needs COM on
    // the calling thread. Running it inline would freeze rendering for as long
    // as the chooser is open, so it gets its own thread and its own apartment.
    // The dialog outlives everything if the user just leaves it sitting there,
    // so this worker carries the mailbox rather than `this`.
    HWND owner = static_cast<HWND>(hwnd_);
    std::thread([mail = mail_, wpath, owner] {
        const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        OPENASINFO info{};
        info.pcszFile  = wpath.c_str();
        info.pcszClass = nullptr;
        // EXEC launches the chosen app; ALLOW_REGISTRATION offers the
        // "always use this app" checkbox, matching Explorer's own dialog.
        info.oaifInFlags = OAIF_EXEC | OAIF_ALLOW_REGISTRATION;
        const HRESULT hr = SHOpenWithDialog(owner, &info);
        if (SUCCEEDED(co)) CoUninitialize();
        // The user cancelling is not an error worth reporting.
        if (FAILED(hr) && hr != HRESULT_FROM_WIN32(ERROR_CANCELLED))
            mail->PostJS("UI.onStatus('Could not open the \"Open with\" dialog.');");
    }).detach();
#else
    (void)0; // POSIX implementation not provided yet.
#endif

    return ultralight::JSValue(true);
}

ultralight::JSValue
ODMApp::JS_OpenReleasesPage(const ultralight::JSObject&,
                            const ultralight::JSArgs&) {
#if defined(_WIN32)
    // The URL is a compile-time constant (see UpdateCheck.h) — the interface
    // has no say in what gets opened, and neither does GitHub's answer.
    const std::wstring url(updates::kReleasesUrl,
                           updates::kReleasesUrl + strlen(updates::kReleasesUrl));
    HINSTANCE h = ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr,
                                SW_SHOWNORMAL);
    if (reinterpret_cast<intptr_t>(h) <= 32) {
        PostJS("UI.onStatus('Could not open the releases page.');");
        return ultralight::JSValue(false);
    }
#endif
    return ultralight::JSValue(true);
}

ultralight::JSValue
ODMApp::JS_InstallUpdate(const ultralight::JSObject& thisObj,
                         const ultralight::JSArgs& args) {
    updates::ReleaseInfo info;
    {
        std::lock_guard<std::mutex> lk(update_slot_->mtx);
        info = update_slot_->info;
    }
    if (info.version.empty() || info.download_url.empty()) {
        return JS_OpenReleasesPage(thisObj, args);
    }

    auto mail = mail_;
    updates::InstallAsync(
        std::move(info),
        [mail](const updates::InstallProgress& p) {
            std::ostringstream js;
            js << "if (window.UI && UI.onUpdateProgress) UI.onUpdateProgress('"
               << EscapeJS(p.stage) << "', " << p.percent << ", '"
               << EscapeJS(p.message) << "');";
            mail->PostJS(js.str());
        },
        [this, mail]() {
            mail->PostTask([this]() {
#if defined(_WIN32)
                g_real_quit = true;
#endif
                OnClose(window_.get());
            });
        });
    return ultralight::JSValue(true);
}

ultralight::JSValue
ODMApp::JS_FileExists(const ultralight::JSObject&,
                      const ultralight::JSArgs& args) {
    if (args.size() < 1 || !args[0].IsString())
        return ultralight::JSValue(false);
    std::string file_path = ToStdStr(args[0].ToString());
    if (file_path.empty()) return ultralight::JSValue(false);
    std::error_code ec;
    return ultralight::JSValue(fs::exists(fs::u8path(file_path), ec) && !ec);
}

ultralight::JSValue
ODMApp::JS_OpenFolder(const ultralight::JSObject&,
                      const ultralight::JSArgs& args) {
    std::string file_path;
    if (args.size() >= 1 && args[0].IsString())
        file_path = ToStdStr(args[0].ToString());
    if (file_path.empty()) {
        PostJS("UI.onStatus('No file selected.');");
        return ultralight::JSValue(false);
    }

    std::error_code ec;
    fs::path p = fs::u8path(file_path);
    if (!fs::exists(p, ec)) {
        PostJS("UI.onStatus('File does not exist.');");
        return ultralight::JSValue(false);
    }

#if defined(_WIN32)
    int wlen = MultiByteToWideChar(CP_UTF8, 0, file_path.c_str(), -1, nullptr, 0);
    if (wlen <= 0) {
        PostJS("UI.onStatus('Failed to open folder.');");
        return ultralight::JSValue(false);
    }
    std::vector<wchar_t> wpath(static_cast<size_t>(wlen));
    MultiByteToWideChar(CP_UTF8, 0, file_path.c_str(), -1, wpath.data(), wlen);

    // Open Explorer with the file selected.
    std::wstring wfile(wpath.data());
    std::wstring params = L"/select,\"" + wfile + L"\"";
    HINSTANCE h = ShellExecuteW(nullptr, L"open", L"explorer.exe", params.c_str(), nullptr, SW_SHOWNORMAL);
    if (reinterpret_cast<intptr_t>(h) <= 32) {
        PostJS("UI.onStatus('Failed to open folder.');");
        return ultralight::JSValue(false);
    }
#else
    (void)0; // POSIX implementation not provided yet.
#endif

    return ultralight::JSValue(true);
}

// Open the folder where downloads are actually saved. Resolution order:
//   1. The optional path argument (the user's configured Options download
//      folder) — used only if it is a real, existing directory. Downloads land
//      directly inside it (no "DownloadManager" subfolder), so we open it
//      as-is.
//   2. <OS Downloads>/DownloadManager — the default location used by
//      JS_StartDownload when no custom folder is configured. Created on demand
//      so the folder is ready even before the first download.
// Returns a JSON string so the JS side can surface a precise toast:
//   {"ok":true,"path":"C:\\..."} | {"ok":false,"reason":"not_found|no_downloads_folder","path":...}
ultralight::JSValue
ODMApp::JS_OpenDownloadsFolder(const ultralight::JSObject&,
                               const ultralight::JSArgs& args) {
    auto make_result = [](bool ok, const std::string& reason,
                          const std::string& path) {
        std::ostringstream json;
        json << "{\"ok\":" << (ok ? "true" : "false")
             << ",\"reason\":\"" << EscapeJS(reason) << "\""
             << ",\"path\":\"" << EscapeJS(path) << "\"}";
        return ultralight::JSValue(json.str().c_str());
    };

#if defined(_WIN32)
    auto open_in_explorer = [](const std::string& path) -> bool {
        std::wstring wp = Utf8ToWide(path);
        HINSTANCE h = ShellExecuteW(nullptr, L"open", wp.c_str(),
                                     nullptr, nullptr, SW_SHOWNORMAL);
        return reinterpret_cast<intptr_t>(h) > 32;
    };
#else
    auto open_in_explorer = [](const std::string&) -> bool { return false; };
#endif

    std::error_code ec;
    std::string preferred;
    if (args.size() >= 1 && args[0].IsString())
        preferred = ToStdStr(args[0].ToString());

    // 1. Honor the user's configured folder when it is an existing directory.
    if (!preferred.empty()) {
        fs::path p = fs::u8path(preferred);
        if (fs::exists(p, ec) && fs::is_directory(p, ec)) {
            if (open_in_explorer(preferred))
                return make_result(true, "", preferred);
        }
        // Fall through: the configured path is missing or invalid; try the
        // default DownloadManager location instead of erroring out outright.
    }

    // 2. <OS Downloads>/DownloadManager — the default download destination.
    //    Created on demand (matches JS_StartDownload's create_directories
    //    behavior) so clicking the menu before any download still opens a
    //    valid, ready-to-use folder.
    std::string dl_folder = GetDownloadsFolder();
    if (dl_folder.empty())
        return make_result(false, "no_downloads_folder", "");

    fs::path dm = fs::u8path(dl_folder) / "DownloadManager";
    fs::create_directories(dm, ec);
    if (ec || !fs::is_directory(dm, ec))
        return make_result(false, "not_found", "");

    std::string s = dm.u8string();
    if (open_in_explorer(s))
        return make_result(true, "", s);

    return make_result(false, "not_found", s);
}

// Permanently delete a downloaded file from disk. Used by the "Delete From
// Disk" context-menu action. Sends the file to the Recycle Bin when possible
// (safer, user can recover); falls back to permanent delete if that fails.
namespace {

// Delete one path, preferring the Recycle Bin so the user can undo. Returns
// true once the path is gone — including when it was never there.
bool DeletePath(const std::string& file_path) {
    std::error_code ec;
    const fs::path fpath = fs::u8path(file_path);
    if (!fs::exists(fpath, ec)) return true;

#if defined(_WIN32)
    // Send to Recycle Bin via SHFileOperationW (double-null-terminated string,
    // fOF flags: silent + allow undo + no confirmation for safety dialogs).
    std::wstring buf = Utf8ToWide(file_path) + L'\0';

    SHFILEOPSTRUCTW op = {0};
    op.hwnd   = nullptr;
    op.wFunc  = FO_DELETE;
    op.pFrom  = buf.c_str();
    op.pTo    = nullptr;
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_NOERRORUI |
                FOF_SILENT;
    if (SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted) return true;
    // Recycle Bin failed (e.g. recycle bin disabled, path on network share)
    // — fall through to permanent delete as a last resort.
#endif

    return fs::remove_all(fpath, ec) > 0;
}

// What an unfinished download leaves beside its output file. The engines in
// Downloader, HlsDownloader, DashDownloader and YtDlpDownloader each write
// some of these; the list lives here so cleanup cannot fall behind the code
// that creates them.
// Each track file is itself a download, so it carries the same sidecars the
// output would: HlsDownloader::RunParsedTrack writes "<track>.hlsmeta" and the
// "<track>.hlsparts" segment DIRECTORY, and DashDownloader::FetchTrack hands
// the track to Downloader, which writes "<track>.odmprog". Miss one of those
// and a cancelled stream leaves a folder of segments behind.
const char* const kPartialSuffixes[] = {
    ".odmprog",          // multi-segment resume sidecar (chunk bitmap)
    ".odmprog.tmp",      // atomic-save staging file
    ".hlsmeta",          // HLS playlist metadata
    ".hlsmeta.tmp",      // atomic-save staging file
    ".hlsparts",         // HLS segment progress
    ".vtrk",             // separate video track, pre-mux
    ".vtrk.hlsmeta",     // playlist metadata for that video track
    ".vtrk.hlsmeta.tmp",
    ".vtrk.hlsparts",    // its segment directory
    ".vtrk.odmprog",     // its resume sidecar (DASH tracks go through Downloader)
    ".vtrk.odmprog.tmp",
    ".vtrk.id",          // which playlist that track came from
    ".atrk",             // separate audio track, pre-mux
    ".atrk.hlsmeta",     // and the same for the audio track
    ".atrk.hlsmeta.tmp",
    ".atrk.hlsparts",
    ".atrk.odmprog",
    ".atrk.odmprog.tmp",
    ".atrk.id",
    ".ytdlp"             // yt-dlp fallback: which format its partial was fetched with
};

} // namespace

// Args[0]: absolute file path. Returns true on success, false otherwise.
ultralight::JSValue
ODMApp::JS_DeleteFile(const ultralight::JSObject&,
                      const ultralight::JSArgs& args) {
    std::string file_path;
    if (args.size() >= 1 && args[0].IsString())
        file_path = ToStdStr(args[0].ToString());
    if (file_path.empty()) {
        PostJS("UI.onStatus('No file path provided.');");
        return ultralight::JSValue(false);
    }

    if (DeletePath(file_path)) return ultralight::JSValue(true);

    PostJS("UI.onStatus('Could not delete the file.');");
    return ultralight::JSValue(false);
}

// Args[0]: the output path of an unfinished download. Removes the partial file
// AND every resume sidecar beside it. Deleting only the partial file would
// leave the sidecars behind, and those are what make a later download to the
// same name resume into a file that no longer exists.
ultralight::JSValue
ODMApp::JS_DeletePartial(const ultralight::JSObject&,
                         const ultralight::JSArgs& args) {
    std::string file_path;
    if (args.size() >= 1 && args[0].IsString())
        file_path = ToStdStr(args[0].ToString());
    if (file_path.empty()) return ultralight::JSValue(false);

    // A path ending in a separator is the default *folder*, not a file: the
    // job was deleted before the engine ever resolved a name. Nothing to do,
    // and removing it would take the download folder with it.
    const char last = file_path.back();
    if (last == '\\' || last == '/') return ultralight::JSValue(true);

    const bool ok = DeletePath(file_path);
    for (const char* suffix : kPartialSuffixes) DeletePath(file_path + suffix);
    return ultralight::JSValue(ok);
}

void ODMApp::JS_RequestMediaInfo(const ultralight::JSObject&,
                                 const ultralight::JSArgs& args) {
    std::string path, req_id;
    if (args.size() >= 1 && args[0].IsString())
        path = ToStdStr(args[0].ToString());
    if (args.size() >= 2 && args[1].IsString())
        req_id = ToStdStr(args[1].ToString());

    // Opening and scanning the file hits the disk (and can take a moment on
    // large MKVs), so run it on a detached worker and post the result back
    // through the mailbox, which stays valid even if the window closes first.
    std::thread([mail = mail_, path, req_id] {
        std::string info_utf8;
#if defined(_WIN32)
        std::error_code ec;
        if (!path.empty() && fs::exists(fs::u8path(path), ec)) {
            MediaInfoDLL::MediaInfo mi;
            // Standard field set (the MediaInfo GUI default), text output.
            mi.Option(L"Complete", L"0");
            mi.Option(L"Output", L"Text");
            if (mi.Open(Utf8ToWide(path)) > 0) {
                info_utf8 = WideToUtf8(mi.Inform().c_str());
                mi.Close();
            }
        }
#endif
        std::ostringstream js;
        js << "if (window.UI && UI.onMediaInfo) UI.onMediaInfo('"
           << EscapeJS(req_id) << "', '" << EscapeJS(info_utf8) << "');";
        mail->PostJS(js.str());
    }).detach();
}

// --- URL probe (Add-Download modal "what IS this link?") --------------------
namespace {

struct ProbeInfo {
    bool        ok = false;
    long        http = 0;
    std::string mime;
    std::string filename;    // from Content-Disposition (may be empty)
    std::string final_url;   // after redirects
    double      size = -1;   // bytes; -1 = unknown
    bool        resumable = false;
    long long   cl_header = -1;   // raw Content-Length seen in headers
};

std::string PercentDecode(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            auto nib = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            const int hi = nib(s[i + 1]), lo = nib(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out += static_cast<char>((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        out += s[i];
    }
    return out;
}

// Header collector: filename, resumability and sizes live in headers only.
size_t ProbeHeaderCb(char* buf, size_t sz, size_t n, void* ud) {
    auto* pi = static_cast<ProbeInfo*>(ud);
    std::string line(buf, sz * n);
    std::string low = line;
    std::transform(low.begin(), low.end(), low.begin(),
                   [](unsigned char c) { return static_cast<char>(tolower(c)); });

    auto value_of = [&](size_t prefix_len) {
        std::string v = line.substr(prefix_len);
        const size_t a = v.find_first_not_of(" \t");
        const size_t b = v.find_last_not_of(" \t\r\n");
        return a == std::string::npos ? std::string() : v.substr(a, b - a + 1);
    };

    if (low.rfind("accept-ranges:", 0) == 0) {
        if (low.find("bytes") != std::string::npos) pi->resumable = true;
    } else if (low.rfind("content-range:", 0) == 0) {
        // "bytes 0-0/12345" -> total size (the 1-byte GET fallback path).
        const size_t slash = line.rfind('/');
        if (slash != std::string::npos) {
            const double total = atof(line.c_str() + slash + 1);
            if (total > 0) pi->size = total;
        }
        pi->resumable = true;
    } else if (low.rfind("content-length:", 0) == 0) {
        pi->cl_header = atoll(value_of(15).c_str());
    } else if (low.rfind("content-disposition:", 0) == 0) {
        const std::string v = value_of(20);
        // RFC 6266: filename*=UTF-8''percent-encoded beats filename="...".
        size_t p = v.find("filename*=");
        if (p != std::string::npos) {
            std::string f = v.substr(p + 10);
            const size_t q = f.find("''");
            if (q != std::string::npos) f = f.substr(q + 2);
            const size_t semi = f.find(';');
            if (semi != std::string::npos) f = f.substr(0, semi);
            pi->filename = PercentDecode(f);
        } else if ((p = v.find("filename=")) != std::string::npos) {
            std::string f = v.substr(p + 9);
            if (!f.empty() && f[0] == '"') {
                const size_t endq = f.find('"', 1);
                f = f.substr(1, endq == std::string::npos ? std::string::npos
                                                          : endq - 1);
            } else {
                const size_t semi = f.find(';');
                if (semi != std::string::npos) f = f.substr(0, semi);
            }
            pi->filename = f;
        }
    }
    return sz * n;
}

// Body sink for the GET fallback: the first payload byte proves the headers
// are complete — abort immediately, we never want the actual file here.
size_t ProbeBodyCb(char*, size_t, size_t, void*) {
    return 0;   // CURLE_WRITE_ERROR -> transfer stops, headers already parsed
}

// One curl attempt. `head` = HEAD request, else GET with Range: 0-0.
ProbeInfo ProbeAttempt(const std::string& url, bool head,
                       const std::string& cookies, const std::string& referrer,
                       const std::string& ua) {
    ProbeInfo pi;
    CURL* curl = curl_easy_init();
    if (!curl) return pi;
    ApplyTlsPolicy(curl);
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 12L);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, ProbeHeaderCb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &pi);
    curl_easy_setopt(curl, CURLOPT_USERAGENT,
                     ua.empty() ? "Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
                                  "AppleWebKit/537.36 (KHTML, like Gecko) "
                                  "Chrome/126.0.0.0 Safari/537.36"
                                : ua.c_str());
    // Same rule as the downloader: cookies go through curl's cookie engine so
    // a redirect off the probed host cannot take them along. ApplyRequestContext
    // raises MAXREDIRS to its own cap, so the probe's tighter one is re-applied
    // after it.
    RequestContext probe_ctx;
    probe_ctx.cookies  = cookies;
    probe_ctx.referrer = referrer;
    ApplyRequestContext(curl, probe_ctx, url, nullptr);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
    if (head) {
        curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
    } else {
        curl_easy_setopt(curl, CURLOPT_RANGE, "0-0");
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, ProbeBodyCb);
    }

    const CURLcode rc = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &pi.http);
    char* ct = nullptr;
    curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &ct);
    if (ct) pi.mime = ct;
    char* eff = nullptr;
    curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &eff);
    if (eff) pi.final_url = eff;
    if (pi.size < 0) {
        // 206 fills size via Content-Range above; otherwise Content-Length
        // is the file size (on HEAD or a server that ignored the Range).
        if (pi.http != 206 && pi.cl_header > 1) pi.size = double(pi.cl_header);
        else {
            curl_off_t cl = -1;
            curl_easy_getinfo(curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &cl);
            if (cl > 1) pi.size = double(cl);
        }
    }
    // The GET fallback aborts on purpose (write error) — that is success.
    pi.ok = (rc == CURLE_OK || (!head && rc == CURLE_WRITE_ERROR)) &&
            pi.http >= 200 && pi.http < 400;
    curl_easy_cleanup(curl);
    return pi;
}

// Escape a value for a JSON string. `<` and `>` are escaped too, which JSON
// permits and JSON.parse undoes: the probe's filename comes straight from a
// remote Content-Disposition header, and neutering the angle brackets at the
// source means a malicious server cannot smuggle markup toward the UI even if
// some future call site forgets to escape on render. U+2028/U+2029 get the
// same treatment as in EscapeJS, since this JSON is delivered inside one.
std::string JsonEsc(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == 0xE2 && i + 2 < s.size() &&
            static_cast<unsigned char>(s[i + 1]) == 0x80 &&
            (static_cast<unsigned char>(s[i + 2]) == 0xA8 ||
             static_cast<unsigned char>(s[i + 2]) == 0xA9)) {
            out += static_cast<unsigned char>(s[i + 2]) == 0xA8 ? "\\u2028"
                                                                : "\\u2029";
            i += 2;
            continue;
        }
        switch (c) {
            case '"':  out += "\\\"";   break;
            case '\\': out += "\\\\";   break;
            case '\n': out += "\\n";    break;
            case '\r': out += "\\r";    break;
            case '\t': out += "\\t";    break;
            case '<':  out += "\\u003c"; break;
            case '>':  out += "\\u003e"; break;
            default:
                if (c < 0x20) { char b[8]; snprintf(b, 8, "\\u%04x", c); out += b; }
                else out += static_cast<char>(c);
        }
    }
    return out;
}

} // namespace

void ODMApp::JS_ProbeUrl(const ultralight::JSObject&,
                         const ultralight::JSArgs& args) {
    auto arg_str = [&](size_t i) {
        return args.size() > i && args[i].IsString() ? ToStdStr(args[i].ToString())
                                                     : std::string();
    };
    const std::string url = arg_str(0), req_id = arg_str(1);
    const std::string cookies = arg_str(2), referrer = arg_str(3), ua = arg_str(4);
    if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) return;

    // Network round-trips must never block the UI thread; same detached
    // worker + PostJS pattern as RequestMediaInfo.
    std::thread([mail = mail_, url, req_id, cookies, referrer, ua] {
        // HEAD first (cheapest); many video CDNs reject it (403/405) or
        // return no useful headers -> retry as a 1-byte ranged GET.
        ProbeInfo pi = ProbeAttempt(url, true, cookies, referrer, ua);
        if (!pi.ok || (pi.mime.empty() && pi.size < 0))
            pi = ProbeAttempt(url, false, cookies, referrer, ua);

        std::ostringstream json;
        json << "{\"ok\":" << (pi.ok ? "true" : "false")
             << ",\"http\":" << pi.http
             << ",\"mime\":\"" << JsonEsc(pi.mime) << "\""
             << ",\"size\":" << (pi.size > 0 ? pi.size : -1)
             << ",\"filename\":\"" << JsonEsc(pi.filename) << "\""
             << ",\"finalUrl\":\"" << JsonEsc(pi.final_url) << "\""
             << ",\"resumable\":" << (pi.resumable ? "true" : "false") << "}";

        std::ostringstream js;
        js << "if (window.UI && UI.onUrlProbe) UI.onUrlProbe('"
           << EscapeJS(req_id) << "', '" << EscapeJS(json.str()) << "');";
        mail->PostJS(js.str());
    }).detach();
}

ultralight::JSValue ODMApp::JS_GetPartInfo(const ultralight::JSObject&,
                                           const ultralight::JSArgs& args) {
    std::string id;
    if (args.size() >= 1 && args[0].IsString())
        id = ToStdStr(args[0].ToString());
    auto it = jobs_.find(id);
    if (it == jobs_.end()) return ultralight::JSValue("{}");
    if (it->second->downloader) {
        std::string json = it->second->downloader->GetPartInfoJson(id);
        return ultralight::JSValue(json.c_str());
    }
    if (it->second->dash) {
        std::string json = it->second->dash->GetPartInfoJson(id);
        return ultralight::JSValue(json.c_str());
    }
    return ultralight::JSValue("{}");
}

void ODMApp::JS_VerifyChecksum(const ultralight::JSObject&,
                               const ultralight::JSArgs& args) {
    auto arg_str = [&](size_t i) {
        return args.size() > i && args[i].IsString() ? ToStdStr(args[i].ToString())
                                                     : std::string();
    };
    const std::string file_path = arg_str(0);
    const std::string expected  = arg_str(1);
    const std::string req_id    = arg_str(2);
    if (file_path.empty() || req_id.empty()) return;

    std::thread([mail = mail_, file_path, expected, req_id] {
        const checksum::Result r = checksum::VerifyFile(file_path, expected);
        // Derive the discrete status string expected by UI.onChecksum and
        // renderPropChecksum ("match" | "mismatch" | "computed" |
        // "invalid_expected" | "io_error").
        const char* status = "io_error";
        if (r.ok) {
            if (r.expected_hex.empty()) status = "computed";
            else                        status = r.matched ? "match" : "mismatch";
        } else if (r.algo == checksum::Algorithm::None) {
            status = "invalid_expected";
        }
        std::ostringstream json;
        json << "{\"ok\":" << (r.ok ? "true" : "false")
             << ",\"status\":\"" << status << "\""
             << ",\"algo\":\"" << JsonEsc(checksum::AlgorithmName(r.algo)) << "\""
             << ",\"actual\":\"" << JsonEsc(r.actual_hex) << "\""
             << ",\"expected\":\"" << JsonEsc(r.expected_hex) << "\""
             << ",\"match\":" << (r.matched ? "true" : "false")
             << ",\"error\":\"" << JsonEsc(r.error) << "\"}";

        std::ostringstream js;
        js << "if (window.UI && UI.onChecksum) UI.onChecksum('"
           << EscapeJS(req_id) << "', '" << EscapeJS(json.str()) << "');";
        mail->PostJS(js.str());
    }).detach();
}

void ODMApp::JS_ScanFile(const ultralight::JSObject&,
                         const ultralight::JSArgs& args) {
    auto arg_str = [&](size_t i) {
        return args.size() > i && args[i].IsString() ? ToStdStr(args[i].ToString())
                                                     : std::string();
    };
    const std::string file_path = arg_str(0);
    const std::string req_id    = arg_str(1);
    if (file_path.empty() || req_id.empty()) return;

    std::thread([mail = mail_, file_path, req_id] {
        const virusscan::Result r = virusscan::ScanFile(file_path);
        std::ostringstream json;
        json << "{\"status\":\"" << virusscan::StatusName(r.status) << "\""
             << ",\"threat\":\"" << JsonEsc(r.threat) << "\""
             << ",\"engine\":\"" << JsonEsc(r.engine) << "\""
             << ",\"detail\":\"" << JsonEsc(r.detail) << "\""
             << ",\"exitCode\":" << r.exit_code << "}";

        std::ostringstream js;
        js << "if (window.UI && UI.onVirusScan) UI.onVirusScan('"
           << EscapeJS(req_id) << "', '" << EscapeJS(json.str()) << "');";
        mail->PostJS(js.str());
    }).detach();
}

ultralight::JSValue
ODMApp::JS_StartFileDrag(const ultralight::JSObject&,
                         const ultralight::JSArgs& args) {
#if defined(_WIN32)
    if (file_drag_active_ || args.size() < 1)
        return ultralight::JSValue(false);

    // Paths are passed as a single newline-delimited string (not a JSArray)
    // because Ultralight's JSArray::operator[] returns a JSPropertyValue proxy
    // that slices to an empty JSValue if copied into a JSValue local.
    std::vector<std::string> raw_paths;
    if (args[0].IsString()) {
        std::string joined = ToStdStr(args[0].ToString());
        size_t start = 0;
        while (start <= joined.size()) {
            size_t nl = joined.find('\n', start);
            std::string part = (nl == std::string::npos)
                ? joined.substr(start)
                : joined.substr(start, nl - start);
            if (!part.empty() && part.back() == '\r') part.pop_back();
            if (!part.empty()) raw_paths.push_back(std::move(part));
            if (nl == std::string::npos) break;
            start = nl + 1;
        }
    }

    std::vector<std::wstring> wpaths;
    for (const std::string& p : raw_paths) {
        if (p.empty()) continue;
        std::wstring wp = Utf8ToWide(p);
        if (wp.empty()) continue;
        // Shell PIDL parsing requires native backslashes.
        std::replace(wp.begin(), wp.end(), L'/', L'\\');

        const DWORD needed = GetFullPathNameW(wp.c_str(), 0, nullptr, nullptr);
        if (needed == 0) continue;
        std::wstring full(needed, L'\0');
        const DWORD written = GetFullPathNameW(wp.c_str(), needed, full.data(), nullptr);
        if (written == 0 || written >= needed) continue;
        full.resize(written);

        const DWORD attrs = GetFileAttributesW(full.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY))
            continue;

        bool dup = false;
        for (const auto& existing : wpaths) {
            if (CompareStringOrdinal(existing.c_str(), -1, full.c_str(), -1, TRUE) == CSTR_EQUAL) {
                dup = true;
                break;
            }
        }
        if (!dup) wpaths.push_back(std::move(full));
    }

    if (wpaths.empty()) {
        PostJS("UI.onStatus('File does not exist on disk.');");
        return ultralight::JSValue(false);
    }

    // Never run SHDoDragDrop synchronously inside a JS callback: it pumps a
    // nested modal message loop while View::FireMouseEvent and JavaScriptCore
    // are still on the stack. Deferring to the next OnUpdate tick keeps the
    // native drag loop completely outside WebKit.
    file_drag_active_ = true;
    PostNativeTask([this, paths = std::move(wpaths)]() {
        RunNativeFileDrag(paths);
    });
    return ultralight::JSValue(true);
#else
    (void)args;
    return ultralight::JSValue(false);
#endif
}

void ODMApp::RunNativeFileDrag(const std::vector<std::wstring>& wpaths) {
#if defined(_WIN32)
    bool dropped = false;
    const size_t file_count = wpaths.size();

    // Abort if the user already released the primary mouse button before OnUpdate ran.
    const int primary_vk = GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON;
    if ((GetAsyncKeyState(primary_vk) & 0x8000) != 0 && !wpaths.empty()) {
        ReleaseCapture();

        std::vector<PIDLIST_ABSOLUTE> pidls;
        pidls.reserve(wpaths.size());
        for (const std::wstring& wp : wpaths) {
            PIDLIST_ABSOLUTE pidl = nullptr;
            if (SUCCEEDED(SHParseDisplayName(wp.c_str(), nullptr, &pidl, 0, nullptr)) && pidl)
                pidls.push_back(pidl);
        }

        if (!pidls.empty()) {
            IShellItemArray* item_array = nullptr;
            if (SUCCEEDED(SHCreateShellItemArrayFromIDLists(
                    static_cast<UINT>(pidls.size()),
                    const_cast<LPCITEMIDLIST*>(pidls.data()),
                    &item_array)) && item_array) {
                IDataObject* data_obj = nullptr;
                if (SUCCEEDED(item_array->BindToHandler(
                        nullptr, BHID_DataObject, IID_PPV_ARGS(&data_obj))) && data_obj) {
                    // Attach the file's Windows thumbnail/icon and enable native
                    // drop description badges ("Copy to Desktop", etc.).
                    IShellItem* first_item = nullptr;
                    if (SUCCEEDED(item_array->GetItemAt(0, &first_item)) && first_item) {
                        IShellItemImageFactory* img_factory = nullptr;
                        if (SUCCEEDED(first_item->QueryInterface(IID_PPV_ARGS(&img_factory))) &&
                            img_factory) {
                            HBITMAP hbmp = nullptr;
                            const SIZE sz{96, 96};
                            if (SUCCEEDED(img_factory->GetImage(
                                    sz, SIIGBF_RESIZETOFIT | SIIGBF_BIGGERSIZEOK, &hbmp)) && hbmp) {
                                IDragSourceHelper2* dsh2 = nullptr;
                                if (SUCCEEDED(CoCreateInstance(
                                        CLSID_DragDropHelper, nullptr, CLSCTX_INPROC_SERVER,
                                        IID_PPV_ARGS(&dsh2))) && dsh2) {
                                    dsh2->SetFlags(DSH_ALLOWDROPDESCRIPTIONTEXT);
                                    BITMAP bm{};
                                    if (GetObjectW(hbmp, sizeof(bm), &bm) > 0 &&
                                        bm.bmWidth > 0 && bm.bmHeight > 0) {
                                        SHDRAGIMAGE sdi{};
                                        sdi.sizeDragImage.cx = bm.bmWidth;
                                        sdi.sizeDragImage.cy = bm.bmHeight;
                                        sdi.ptOffset.x       = bm.bmWidth / 2;
                                        sdi.ptOffset.y       = bm.bmHeight / 2;
                                        sdi.hbmpDragImage    = hbmp;
                                        sdi.crColorKey       = CLR_INVALID;
                                        if (SUCCEEDED(dsh2->InitializeFromBitmap(&sdi, data_obj))) {
                                            hbmp = nullptr; // owned by the drag helper now
                                        }
                                    }
                                    dsh2->Release();
                                }
                                if (hbmp) DeleteObject(hbmp);
                            }
                            img_factory->Release();
                        }
                        first_item->Release();
                    }

                    // Allow Copy and Link only: omitting Move prevents Explorer
                    // from silently relocating downloaded files out of ODM's
                    // Downloads folder when dropped on the same drive.
                    DWORD effect = DROPEFFECT_NONE;
                    const HRESULT hr = SHDoDragDrop(
                        nullptr, data_obj, nullptr,
                        DROPEFFECT_COPY | DROPEFFECT_LINK, &effect);
                    dropped = (hr == DRAGDROP_S_DROP && effect != DROPEFFECT_NONE);
                    data_obj->Release();
                }
                item_array->Release();
            }
            for (PIDLIST_ABSOLUTE p : pidls) CoTaskMemFree(p);
        }
    }

    // SHDoDragDrop consumed the real WM_LBUTTONUP; synthesize an off-view
    // release so WebCore does not stay stuck thinking the button is held down.
    if (overlay_ && overlay_->view()) {
        ultralight::MouseEvent evt{};
        evt.type   = ultralight::MouseEvent::kType_MouseUp;
        evt.button = ultralight::MouseEvent::kButton_Left;
        evt.x      = -1;
        evt.y      = -1;
        overlay_->view()->FireMouseEvent(evt);
    }

    file_drag_active_ = false;
    std::ostringstream js;
    js << "if (window.UI && UI.onFileDragEnd) UI.onFileDragEnd("
       << (dropped ? "true" : "false") << ", " << file_count << ");";
    PostJS(js.str());
#else
    (void)wpaths;
#endif
}

ultralight::JSValue
ODMApp::JS_ReadClipboardText(const ultralight::JSObject&,
                             const ultralight::JSArgs&) {
#if defined(_WIN32)
    std::string result;
    if (OpenClipboard(static_cast<HWND>(hwnd_))) {
        HANDLE h = GetClipboardData(CF_UNICODETEXT);
        if (h) {
            result = ReadGlobalWideAsUtf8(h);
        } else {
            HANDLE ha = GetClipboardData(CF_TEXT);
            if (ha) result = ReadGlobalAnsiAsUtf8(ha);
        }
        CloseClipboard();
    }
    return ultralight::JSValue(result.c_str());
#else
    return ultralight::JSValue("");
#endif
}

ultralight::JSValue
ODMApp::JS_PickTextFile(const ultralight::JSObject&,
                        const ultralight::JSArgs&) {
#if defined(_WIN32)
    wchar_t buf[MAX_PATH] = {0};
    OPENFILENAMEW ofn{};
    ofn.lStructSize  = sizeof(ofn);
    ofn.hwndOwner    = static_cast<HWND>(hwnd_);
    ofn.lpstrFile    = buf;
    ofn.nMaxFile     = MAX_PATH;
    ofn.lpstrTitle   = L"Import URL list (.txt)";
    ofn.lpstrFilter  = L"Text Files (*.txt)\0*.txt\0All Files (*.*)\0*.*\0";
    ofn.nFilterIndex = 1;
    ofn.Flags        = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return ultralight::JSValue("");
    std::string text = ReadTextFileUtf8(buf);
    return ultralight::JSValue(text.c_str());
#else
    return ultralight::JSValue("");
#endif
}

ultralight::JSValue
ODMApp::JS_MoveRenameFile(const ultralight::JSObject&,
                          const ultralight::JSArgs& args) {
    auto reply = [](bool ok, const std::string& path,
                    const std::string& name, const std::string& err) {
        std::ostringstream json;
        json << "{\"ok\":" << (ok ? "true" : "false")
             << ",\"path\":\"" << JsonEsc(path) << "\""
             << ",\"name\":\"" << JsonEsc(name) << "\""
             << ",\"error\":\"" << JsonEsc(err) << "\"}";
        return ultralight::JSValue(json.str().c_str());
    };

    if (args.size() < 2 || !args[0].IsString() || !args[1].IsString())
        return reply(false, "", "", "Invalid arguments.");

    const std::string old_path = ToStdStr(args[0].ToString());
    std::string new_name = ToStdStr(args[1].ToString());
    std::string new_dir;
    if (args.size() >= 3 && args[2].IsString())
        new_dir = ToStdStr(args[2].ToString());

    auto trim = [](std::string s) {
        const size_t a = s.find_first_not_of(" \t\r\n");
        if (a == std::string::npos) return std::string();
        const size_t b = s.find_last_not_of(" \t\r\n");
        return s.substr(a, b - a + 1);
    };
    new_name = trim(new_name);
    new_dir  = trim(new_dir);

    if (old_path.empty())
        return reply(false, "", "", "File path is not available.");
    if (new_name.empty() || new_name == "." || new_name == "..")
        return reply(false, "", "", "Please enter a valid file name.");
    for (unsigned char c : new_name) {
        if (c < 0x20 || c == '<' || c == '>' || c == ':' || c == '"' ||
            c == '/' || c == '\\' || c == '|' || c == '?' || c == '*') {
            return reply(false, "", "",
                         "File name contains invalid characters (< > : \" / \\ | ? *).");
        }
    }

#if defined(_WIN32)
    // Refuse moving a file owned by an active download job.
    std::wstring w_old = Utf8ToWide(old_path);
    std::replace(w_old.begin(), w_old.end(), L'/', L'\\');
    for (const auto& kv : jobs_) {
        if (!kv.second || !kv.second->IsRunning() || kv.second->out_path.empty())
            continue;
        std::wstring w_active = Utf8ToWide(kv.second->out_path);
        std::replace(w_active.begin(), w_active.end(), L'/', L'\\');
        if (CompareStringOrdinal(w_old.c_str(), -1, w_active.c_str(), -1, TRUE) == CSTR_EQUAL) {
            return reply(false, "", "", "Pause the download before moving or renaming.");
        }
    }

    std::error_code ec;
    const fs::path src_path = fs::u8path(old_path);
    if (!fs::exists(src_path, ec) || fs::is_directory(src_path, ec))
        return reply(false, "", "", "File does not exist on disk.");

    fs::path dst_dir = new_dir.empty() ? src_path.parent_path() : fs::u8path(new_dir);
    if (dst_dir.empty())
        return reply(false, "", "", "Destination folder is invalid.");

    fs::create_directories(dst_dir, ec);
    if (ec || !fs::is_directory(dst_dir, ec))
        return reply(false, "", "", "Could not access or create destination folder.");

    const fs::path dst_path = dst_dir / fs::u8path(new_name);
    std::wstring w_dst = dst_path.wstring();
    std::replace(w_dst.begin(), w_dst.end(), L'/', L'\\');

    // Exact same path: nothing to move.
    if (w_old == w_dst)
        return reply(true, dst_path.u8string(), new_name, "");

    // Allow case-only renames on NTFS; reject overwriting another distinct file.
    const bool same_ci =
        CompareStringOrdinal(w_old.c_str(), -1, w_dst.c_str(), -1, TRUE) == CSTR_EQUAL;
    if (!same_ci && fs::exists(dst_path, ec))
        return reply(false, "", "", "A file with that name already exists in the destination folder.");

    // MOVEFILE_COPY_ALLOWED handles both atomic same-volume renames and
    // cross-drive moves (e.g. C:\Downloads -> D:\Videos).
    if (!MoveFileExW(w_old.c_str(), w_dst.c_str(), MOVEFILE_COPY_ALLOWED)) {
        const DWORD err = GetLastError();
        if (err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION)
            return reply(false, "", "", "File is currently open in another program.");
        if (err == ERROR_ACCESS_DENIED)
            return reply(false, "", "", "Access denied when moving the file.");
        return reply(false, "", "", "Could not move or rename the file.");
    }

    const std::string final_path = dst_path.u8string();
    return reply(true, final_path, new_name, "");
#else
    return reply(false, "", "", "Not supported on this platform.");
#endif
}

void ODMApp::JS_NotifyComplete(const ultralight::JSObject&,
                               const ultralight::JSArgs& args) {
#if defined(_WIN32)
    std::string title = "Download Complete";
    std::string body;
    bool show_toast = true;
    bool play_sound = true;
    if (args.size() >= 1 && args[0].IsString()) title = ToStdStr(args[0].ToString());
    if (args.size() >= 2 && args[1].IsString()) body  = ToStdStr(args[1].ToString());
    if (args.size() >= 3 && args[2].IsBoolean()) show_toast = args[2].ToBoolean();
    if (args.size() >= 4 && args[3].IsBoolean()) play_sound = args[3].ToBoolean();

    if (show_toast && g_tray_wnd && g_tray_added) {
        auto* payload = new TrayNotifyPayload{Utf8ToWide(title), Utf8ToWide(body)};
        if (!PostMessageW(g_tray_wnd, WM_ODM_TRAY_NOTIFY, 0,
                          reinterpret_cast<LPARAM>(payload))) {
            delete payload;
        }
    }
    if (play_sound) {
        if (!PlaySoundW(L"Notification.Default", nullptr,
                        SND_ALIAS | SND_ASYNC | SND_NODEFAULT)) {
            MessageBeep(MB_ICONASTERISK);
        }
    }
#else
    (void)args;
#endif
}

void ODMApp::OnLinkDragHover(bool hovering) {
    std::ostringstream js;
    js << "if (window.UI && UI.onLinkDragHover) UI.onLinkDragHover("
       << (hovering ? "true" : "false") << ");";
    PostJS(js.str());
}

void ODMApp::OnDroppedUrls(const std::vector<std::string>& urls) {
    if (urls.empty()) return;
    PostNativeTask([this, urls]() {
        BringWindowToFront();
        std::ostringstream json;
        json << "[";
        for (size_t i = 0; i < urls.size(); ++i) {
            if (i > 0) json << ",";
            json << "\"" << JsonEsc(urls[i]) << "\"";
        }
        json << "]";
        std::ostringstream js;
        js << "if (window.UI && UI.onDroppedUrls) UI.onDroppedUrls('"
           << EscapeJS(json.str()) << "');";
        PostJS(js.str());
    });
}

// --- Engine callbacks ------------------------------------------------------

void ODMApp::OnProgress(const ProgressInfo& info) {
    double pct = 0;
    if (info.total_bytes > 0)
        pct = std::min(100.0, (info.downloaded_bytes / info.total_bytes) * 100.0);

    std::ostringstream js;
    // The last three arguments are the RAW byte counts. The UI must compute
    // its ETA from these, never from the humanized strings — those use
    // independently chosen units (e.g. "512 KB" vs "3.5 MB/s"), and mixing
    // their parseFloat() values yields a garbage ETA.
    js << "UI.onProgress('"
       << EscapeJS(info.id) << "', "
       << pct << ", '"
       << EscapeJS(HumanSize(info.downloaded_bytes)) << "', '"
       << EscapeJS(info.total_bytes > 0 ? HumanSize(info.total_bytes) : std::string("?"))
       << "', " << info.active_parts << ", '"
       << EscapeJS(HumanSize(info.speed_bps)) << "/s"
       << "', " << static_cast<unsigned long long>(info.downloaded_bytes)
       << ", " << static_cast<unsigned long long>(info.total_bytes)
       << ", " << static_cast<unsigned long long>(info.speed_bps)
       << ");";
    PostJS(js.str());
}

void ODMApp::OnComplete(const DownloadResult& result) {
    // Authoritative final size on disk so fast downloads (which finish before
    // a throttled progress tick) and HLS/muxed outputs (whose total_bytes is
    // unknown upfront) never settle at "0 B" or "?".
    double final_bytes = 0;
    if (result.status == DownloadStatus::Completed && !result.file_path.empty()) {
        std::error_code ec;
        auto sz = fs::file_size(fs::u8path(result.file_path), ec);
        if (!ec) final_bytes = static_cast<double>(sz);
    }
    if (final_bytes <= 0) {
        final_bytes = result.total_bytes > 0 ? result.total_bytes : result.downloaded_bytes;
    }

    std::ostringstream js;
    js << "UI.onComplete('"
       << EscapeJS(result.id) << "', '"
       << (result.status == DownloadStatus::Completed ? "ok" :
           result.status == DownloadStatus::Stopped   ? "stopped" : "error")
       << "', '" << EscapeJS(result.file_path) << "', '"
       << EscapeJS(result.error_message) << "', '"
       << EscapeJS(final_bytes > 0 ? HumanSize(final_bytes) : std::string("")) << "', "
       << static_cast<unsigned long long>(final_bytes > 0 ? final_bytes : 0) << ");";
    PostJS(js.str());

    // Disk usage changed after a download finished/stopped, refresh the widget.
    PostJS("if (typeof updateDiskWidget === 'function') updateDiskWidget();");
}

// --- Browser bridge --------------------------------------------------------

void ODMApp::OnExternalDownload(const BridgePayload& payload) {
    // Marshal to the main thread: window focus and JS evaluation are only
    // safe there. The payload is copied into the task.
    PostNativeTask([this, payload] {
        BringWindowToFront();
        // Extra request headers captured by the extension are forwarded as a
        // JSON object so the UI can attach them to the next StartDownload
        // context (JS_StartDownload parses the "headers." prefix into
        // RequestContext::extra_headers).
        std::ostringstream hdrs;
        hdrs << "{";
        bool first = true;
        for (const auto& kv : payload.headers) {
            if (!first) hdrs << ",";
            first = false;
            hdrs << "\"" << EscapeJS(kv.first) << "\":\""
                 << EscapeJS(kv.second) << "\"";
        }
        hdrs << "}";
        std::ostringstream js;
        js << "if (window.UI && UI.onExternalDownload) UI.onExternalDownload('"
           << EscapeJS(payload.url) << "', '"
           << EscapeJS(payload.filename) << "', '"
           << EscapeJS(payload.referrer) << "', '"
           << EscapeJS(payload.cookies) << "', '"
           << EscapeJS(payload.cookie_jar) << "', '"
           << EscapeJS(payload.user_agent) << "', '"
           << EscapeJS(hdrs.str()) << "', '"
           << EscapeJS(payload.type) << "', '"
           << EscapeJS(payload.audio_url) << "', '"
           << EscapeJS(payload.height) << "');";
        PostJS(js.str());
    });
}

void ODMApp::BringWindowToFront() {
#if defined(_WIN32)
    HWND hwnd = static_cast<HWND>(hwnd_);
    if (!hwnd) return;

    // Unhide (from tray) or un-minimize first.
    if (IsIconic(hwnd))
        ShowWindow(hwnd, SW_RESTORE);
    else
        ShowWindow(hwnd, SW_SHOW);

    // Windows blocks SetForegroundWindow from background processes (foreground
    // lock). The bridge request originates from the browser — which is the
    // actual foreground process — so ODM is just a background socket server
    // receiving the hand-off. The AttachThreadInput trick merges our input
    // queue with the foreground window's thread, which makes Windows treat
    // our SetForegroundWindow call as if it came from the foreground process
    // itself. This is what makes the window reliably pop to the front even
    // when the browser (or its Save-As dialog) currently holds focus.
    HWND fore = GetForegroundWindow();
    DWORD foreTID = fore ? GetWindowThreadProcessId(fore, nullptr) : 0;
    DWORD myTID = GetCurrentThreadId();
    bool attached = false;
    if (foreTID && foreTID != myTID) {
        attached = AttachThreadInput(myTID, foreTID, TRUE);
    }

    BringWindowToTop(hwnd);
    SetForegroundWindow(hwnd);
    SetFocus(hwnd);

    if (attached)
        AttachThreadInput(myTID, foreTID, FALSE);

    // SetForegroundWindow's return value is unreliable — it can return TRUE
    // while merely flashing the taskbar. Check the actual foreground window
    // and fall back to flashing if we didn't actually get focus.
    if (GetForegroundWindow() != hwnd) {
        FLASHWINFO fi{};
        fi.cbSize    = sizeof(fi);
        fi.hwnd      = hwnd;
        fi.dwFlags   = FLASHW_ALL | FLASHW_TIMERNOFG;
        fi.uCount    = 3;
        fi.dwTimeout = 0;
        FlashWindowEx(&fi);
    }
#endif
}

// --- Thread-safe JS dispatch ----------------------------------------------

void ODMApp::Mailbox::PostJS(const std::string& script) {
    std::lock_guard<std::mutex> lk(mtx);
    if (!open) return;   // shutting down: the queue will never be drained again
    js.push(script);
    // AppCore's run loop polls OnUpdate frequently; no explicit wake needed.
}

void ODMApp::Mailbox::PostTask(std::function<void()> fn) {
    std::lock_guard<std::mutex> lk(mtx);
    if (!open) return;
    tasks.push(std::move(fn));
}

void ODMApp::Mailbox::Close() {
    std::lock_guard<std::mutex> lk(mtx);
    open = false;
    // Queued tasks capture the app; dropping them here means a task enqueued
    // moments before the close can never run against a half-torn-down app.
    std::queue<std::string>().swap(js);
    std::queue<std::function<void()>>().swap(tasks);
}

void ODMApp::PostJS(const std::string& script) { mail_->PostJS(script); }

void ODMApp::PostNativeTask(std::function<void()> fn) {
    mail_->PostTask(std::move(fn));
}

} // namespace odm
