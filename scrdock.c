/*
 * scrdock — floating toolbar for scrcpy (Win32, pure C)
 *
 * - Auto-launches scrcpy.exe from its own directory (or attaches to a
 *   running instance), then docks to the right edge of the scrcpy window.
 * - Follows the scrcpy window via SetWinEventHook(WINEVENT_OUTOFCONTEXT):
 *   the hook is installed on the UI thread that runs the message loop, and
 *   the callback is always invoked on that same thread while it pumps
 *   messages (hard constraint: no cross-thread callbacks, never stop pumping).
 * - Simple controls are injected with "adb shell input keyevent".
 *   Android keycodes: HOME=3 BACK=4 VOL_UP=24 VOL_DOWN=25 POWER=26
 *   APP_SWITCH=187 (same mapping QtScrcpy uses).
 * - Screenshot: "adb exec-out screencap -p" redirected to a file on a worker
 *   thread (validated against the PNG magic, with a /sdcard + pull fallback).
 * - Device tracking via a light "adb devices" poll (1.5 s, change-driven);
 *   the manager window (设备/参数/路径 tabs) picks the target device, edits
 *   options and paths, and shows scrcpy's stderr on failures. scrcpy is
 *   always launched with -s <serial>; an unexpected disconnect (scrcpy exit
 *   code 2) auto-reconnects once the device is back (bounded attempts).
 *
 * Build: see build.bat (cl /W4 /O2 /utf-8).
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include <windows.h>
#include <windowsx.h>
#include <tlhelp32.h>
#include <process.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <commctrl.h>
#include <commdlg.h>
#include <wincrypt.h>
#include "qrcodegen.h"
#include "config_store.h"
#include "state.h"

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "comdlg32.lib")

#define WM_APP_DEVLIST  (WM_APP + 1)  /* wp: struct DevList* (owned)   */
#define WM_APP_DEVMETA  (WM_APP + 2)  /* wp: struct DevMetaBatch*      */
#define WM_APP_SHOTDONE (WM_APP + 3)
#define WM_APP_PROCEXIT (WM_APP + 4)  /* wp: exit code, lp: proc gen   */
#define WM_APP_DETECTED (WM_APP + 5)  /* wp: heap wchar[] text         */
#define WM_APP_WIFIDONE (WM_APP + 6)  /* wp: heap WifiResult*          */
#define WM_APP_SESEXIT  (WM_APP + 7)  /* wp: session index, lp: exit code */
#define WM_APP_QREVENT  (WM_APP + 8)  /* lp: owned struct QrEvent* */
#define WM_APP_ACTIVATE (WM_APP + 9) /* another launch requests the manager */
#define WM_APP_DEVSTALE (WM_APP + 10) /* wp: last probe error code */

#define TIMER_HUNT  1  /* 200 ms: poll for the scrcpy window            */
#define TIMER_SYNC  2  /* 500 ms: safety net (missed events, pid polls) */
#define TIMER_FLASH 3  /* 1.2 s: screenshot result flash                */
#define TIMER_TIP   4  /* 350 ms: tooltip dwell delay                   */
#define TIMER_RECONN 5 /* 1.5 s: one-shot reconnect delay               */
#define TIMER_BG_RECONN 6 /* 1.5 s: reconnect background sessions       */

#define IDM_REDOCK 100
#define IDM_EXIT   101

/* Dock metrics in 96-dpi units, scaled at runtime. */
#define DOCK_GAP_X96 0
#define DOCK_YOFF96  30

/* Layout metrics in 96-dpi units. */
#define BTN_SIZE_96 40
#define BTN_GAP_96  6
#define PAD_96      6

enum {
    ID_HOME, ID_BACK, ID_APPSW, ID_POWER, ID_VOLUP, ID_VOLDN,
    ID_NOTIF, ID_CC, ID_PIN, ID_SHOT, ID_MGR, ID_CLOSE, ID_COUNT
};

struct Btn {
    const wchar_t *glyph;  /* Segoe MDL2 Assets codepoint */
    const wchar_t *label;  /* ASCII fallback if the font is missing */
    const wchar_t *tip;
};

static const struct Btn kBtns[ID_COUNT] = {
    { L"\uE80F", L"HOME", L"主屏幕 Home" },
    { L"\uE72B", L"BACK", L"返回 Back" },
    { L"\uE7C4", L"REC",  L"最近任务 App switch" },
    { L"\uE7E8", L"PWR",  L"电源 Power（会灭屏，镜像继续）" },
    { L"\uE767", L"V+",   L"音量+ Volume up" },
    { L"\uE74F", L"V-",   L"音量− Volume down" },
    { L"\uE7E7", L"BELL", L"展开通知栏" },
    { L"\uE713", L"CC",   L"展开控制中心" },
    { L"\uE718", L"PIN",  L"窗口置顶（scrcpy + 工具栏）" },
    { L"\uE722", L"SHOT", L"截图 Screenshot" },
    { L"\uE712", L"···",  L"管理：设备 / 参数 / 路径" },
    { L"\uE8BB", L"X",    L"关闭（同时退出 scrcpy）" },
};

static const int kKeycode[ID_COUNT] = { 3, 4, 187, 26, 24, 25, 0, 0, 0, 0, 0, 0 };

/* scrcpy shortcut keys (MOD=lalt, pinned at launch; see launch_scrcpy). */
static const WORD kVk[ID_COUNT] =
    { 'H', 'B', 'S', 'P', VK_UP, VK_DOWN, 'N', 0, 0, 0, 0, 0 };

#define DEV_MAX 8

struct DevInfo {
    wchar_t serial[64];
    wchar_t state[16];       /* device / offline / unauthorized / ... */
};

struct DevList {
    int count;
    struct DevInfo v[DEV_MAX];
};

struct DevMeta {
    wchar_t serial[64];
    wchar_t model[64];
    wchar_t android[16];
    int battery;             /* percent, -1 = unknown */
    wchar_t ip[20];          /* wlan address of USB devices, empty = n/a */
};

struct DevMetaBatch {
    int count;
    int scrW, scrH;          /* wm size of the selected device (0 = skip) */
    wchar_t selected[64];
    struct DevMeta v[DEV_MAX];
};

struct Config {
    wchar_t serial[128];
    wchar_t scrcpy[MAX_PATH];   /* empty = auto-locate scrcpy.exe       */
    wchar_t scrcpy_args[512];
    wchar_t adb[MAX_PATH];
    BOOL close_on_exit;
    int control;             /* 0=auto 1=shortcut 2=adb */
    int bitrate;             /* Mbps;  0 = scrcpy default               */
    int max_size;            /* 0 = default                             */
    int max_fps;             /* 0 = default                             */
    BOOL turn_screen_off;
    BOOL stay_awake;
    BOOL no_audio;
    BOOL show_touches;
    BOOL auto_reconnect;
    int reconnect_attempts;
    BOOL wireless;           /* launch with --tcpip (USB -> WiFi switch) */
};

#define TIP_STATUS_LEN (MAX_PATH + 32)

struct Scrdock {
    HWND hwnd;              /* toolbar window                       */
    HWND tips;              /* tooltip control                      */
    HWND target;            /* scrcpy SDL window                    */
    DWORD pid;              /* scrcpy pid                           */
    HANDLE hProc;           /* scrcpy process (NULL in fallback)    */
    HWINEVENTHOOK hookObj;  /* EVENT_OBJECT_* range                 */
    HWINEVENTHOOK hookSys;  /* EVENT_SYSTEM_MINIMIZE* range         */
    HFONT fGlyph;           /* Segoe MDL2 Assets                    */
    HFONT fUi;              /* Segoe UI (fallback labels)           */
    HANDLE hNul;            /* inheritable NUL writer for adb       */
    int hover, pressed, flashBtn;
    bool flashOk;
    bool tracking;          /* TrackMouseEvent armed                */
    bool manual;            /* user dragged the toolbar away        */
    bool shotBusy;
    bool launched;          /* we started scrcpy (vs attached)      */
    bool attached;          /* foreign process: device identity is unknown */
    bool shown;
    bool everDocked;
    bool closing;
    bool adbOk;
    bool glyphsOk;
    bool devNone;
    bool pinned;             /* window always-on-top toggle       */
    int scrW, scrH;         /* device screen size for swipe fallback */
    int tipShownFor;        /* button index whose tooltip is visible  */
    POINT mousePt;          /* last mouse position (screen coords)    */
    bool pinned_mod;        /* we launched scrcpy with --shortcut-mod=lalt */
    ULONGLONG launchTick;
    /* manager + device tracking */
    struct DevList *devList;    /* latest track-devices snapshot (owned)  */
    struct DevMetaBatch devMeta;
    bool metaBusy;
    bool metaPending;
    HANDLE hTrack;          /* device-poller thread handle              */
    HANDLE trackStop;       /* manual-reset stop event for the poller   */
    bool trackOn;           /* tracker thread started                   */
    HANDLE hErr;            /* scrcpy stderr pipe, read end             */
    char errBuf[4096];      /* rolling tail of scrcpy stderr (UTF-8)    */
    unsigned procGen;       /* bumped per launch; tags stale PROCEXIT    */
    bool reconnPending;
    int reconnAttempts;
    bool bootLaunch;        /* launch after the first DEVLIST (serial)  */
    wchar_t errLine[256];   /* last ERROR line from scrcpy stderr       */
    wchar_t exeDir[MAX_PATH];
    wchar_t scrcpyPath[MAX_PATH];
    wchar_t adbPath[MAX_PATH];
    wchar_t serial[128];
    wchar_t tipStatus[TIP_STATUS_LEN];
    RECT btnRc[ID_COUNT];
    int w, h;               /* window size (dpi-scaled)             */
    RECT lastDock;          /* dedupe                               */
    struct Config cfg;
    ScrdockSnapshotState state_snapshot;
    ScrdockSessionTable state_sessions;
};

static struct Scrdock g;
static HINSTANCE g_hInst;

/* ---- multi-session model ------------------------------------------------
 *
 * Up to SES_MAX scrcpy sessions run side by side, one per device. The
 * ACTIVE session's handles live in g.* (pid/hProc/hErr/target/gen/...), so
 * every existing code path (toolbar, shortcuts, dock, reconnect) keeps
 * operating on exactly one session with no changes. Background sessions
 * keep their handles in their slot; promoting a slot swaps the fields
 * between g.* and the previous active slot (ses_become_active). */

#define SES_MAX 4

struct Session {
    bool used;
    wchar_t serial[64];
    DWORD pid;
    HANDLE hProc;            /* NULL while this slot IS the active one */
    HANDLE hErr;
    HWND target;
    unsigned gen;
    ULONGLONG launchTick;
    int reconnAttempts;
    bool reconnPending;
    bool pinned_mod;
    bool stopRequested;     /* explicit disconnect must not reconnect */
};

static struct Session g_ses[SES_MAX];
static int g_active = -1;   /* slot whose handles currently live in g.* */
static unsigned g_genSeq;   /* unique generation counter across sessions */

static int ses_find(const wchar_t *serial)
{
    int i;
    for (i = 0; i < SES_MAX; i++) {
        if (g_ses[i].used && wcscmp(g_ses[i].serial, serial) == 0) {
            return i;
        }
    }
    return -1;
}

static int ses_free_slot(void)
{
    int i;
    for (i = 0; i < SES_MAX; i++) {
        if (!g_ses[i].used) {
            return i;
        }
    }
    return -1;
}

static void ses_free(int idx)
{
    if (idx < 0 || idx >= SES_MAX || !g_ses[idx].used) {
        return;
    }
    if (g_ses[idx].hErr) {
        CloseHandle(g_ses[idx].hErr);
    }
    if (g_ses[idx].hProc) {
        CloseHandle(g_ses[idx].hProc);
    }
    ZeroMemory(&g_ses[idx], sizeof(g_ses[idx]));
    if (g_active == idx) {
        g_active = -1;
    }
}

static int ses_first_used(void)
{
    int i;
    for (i = 0; i < SES_MAX; i++) {
        if (g_ses[i].used) {
            return i;
        }
    }
    return -1;
}

/* forward declarations for cross-section calls (single translation unit) */
static void hooks_install(DWORD pid);
static void hooks_remove(void);
static void hunting_start(void);
static void err_drain(bool final);
static void mgr_open(void);
static void mgr_refresh(void);
static void mgr_toggle(void);
static void meta_spawn(void);
static bool dev_online(const wchar_t *serial);
static void reconn_arm(void);
static void ses_become_active(int idx);
static bool ses_disconnect_selected(const wchar_t *serial);
static const wchar_t *wifi_ip_of(const wchar_t *serial);
static const wchar_t *wifi_serial_of_ip(const wchar_t *ip);
static bool state_ids_for_serial(const wchar_t *serial,
                                 wchar_t *device_id, size_t device_id_cch,
                                 wchar_t *connection_id, size_t connection_id_cch);
static void state_session_begin_for_serial(const wchar_t *serial,
                                           const wchar_t *command,
                                           uint64_t started_at);
static void state_session_finish_for_serial(const wchar_t *serial,
                                            int exit_code,
                                            uint64_t ended_at);

/* ------------------------------------------------------------------ */
/* small utilities                                                     */

static void dbg_log(const wchar_t *fmt, ...)
{
    wchar_t buf[512];
    va_list ap;
    va_start(ap, fmt);
    vswprintf(buf, 512, fmt, ap);
    va_end(ap);
    OutputDebugStringW(buf);
}

static void init_dpi(void)
{
    /* Must run before any window is created, and must reach per-monitor
     * awareness: scrcpy/SDL3 is per-monitor DPI aware, and only matching
     * awareness keeps GetWindowRect(target) in true screen coordinates. */
    if (!SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
        if (!SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE)) {
            SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_SYSTEM_AWARE);
        }
    }
}

static void get_exe_dir(wchar_t out[MAX_PATH])
{
    DWORD n = GetModuleFileNameW(NULL, out, MAX_PATH);
    wchar_t *p = (n > 0 && n < MAX_PATH) ? wcsrchr(out, L'\\') : NULL;
    if (p) {
        *p = L'\0';
    } else {
        wcscpy(out, L".");
    }
}

static void dir_of(const wchar_t *path, wchar_t *out, size_t cch)
{
    wcsncpy(out, path, cch - 1);
    out[cch - 1] = L'\0';
    wchar_t *p = wcsrchr(out, L'\\');
    if (p) {
        *p = L'\0';
    }
}

static bool file_exists(const wchar_t *path)
{
    DWORD attr = GetFileAttributesW(path);
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

/* Try exeDir\name, then extraDir\name, then the PATH. */
static bool find_tool(const wchar_t *name, const wchar_t *extra_dir,
                      wchar_t out[MAX_PATH])
{
    wchar_t buf[MAX_PATH];
    swprintf(buf, MAX_PATH, L"%s\\%s", g.exeDir, name);
    if (file_exists(buf)) {
        wcsncpy(out, buf, MAX_PATH - 1);
        out[MAX_PATH - 1] = L'\0';
        return true;
    }
    if (extra_dir && extra_dir[0]) {
        swprintf(buf, MAX_PATH, L"%s\\%s", extra_dir, name);
        if (file_exists(buf)) {
            wcsncpy(out, buf, MAX_PATH - 1);
            out[MAX_PATH - 1] = L'\0';
            return true;
        }
    }
    wchar_t *file_part = NULL;
    if (SearchPathW(NULL, name, L".exe", MAX_PATH, out, &file_part) > 0) {
        return true;
    }
    return false;
}

static void config_path(wchar_t out[MAX_PATH])
{
    swprintf(out, MAX_PATH, L"%s\\scrdock.ini", g.exeDir);
}

static void ini_load(void)
{
    wchar_t ini[MAX_PATH];
    struct ConfigStore stored;
    bool migrate = false;

    config_path(ini);
    if (!config_store_load(ini, &stored, &migrate)) {
        config_store_defaults(&stored);
        dbg_log(L"config: load failed, using defaults (%lu)\n", GetLastError());
    }
    wcsncpy_s(g.cfg.serial, _countof(g.cfg.serial), stored.serial, _TRUNCATE);
    wcsncpy_s(g.cfg.scrcpy, _countof(g.cfg.scrcpy), stored.scrcpy, _TRUNCATE);
    wcsncpy_s(g.cfg.scrcpy_args, _countof(g.cfg.scrcpy_args),
              stored.scrcpy_args, _TRUNCATE);
    wcsncpy_s(g.cfg.adb, _countof(g.cfg.adb), stored.adb, _TRUNCATE);
    g.cfg.close_on_exit = stored.close_on_exit;
    g.cfg.control = stored.control;
    g.cfg.bitrate = stored.bitrate;
    g.cfg.max_size = stored.max_size;
    g.cfg.max_fps = stored.max_fps;
    g.cfg.turn_screen_off = stored.turn_screen_off;
    g.cfg.stay_awake = stored.stay_awake;
    g.cfg.no_audio = stored.no_audio;
    g.cfg.show_touches = stored.show_touches;
    g.cfg.auto_reconnect = stored.auto_reconnect;
    g.cfg.reconnect_attempts = stored.reconnect_attempts;
    g.cfg.wireless = stored.wireless;
    if (migrate && !config_store_save_atomic(ini, &stored)) {
        dbg_log(L"config: migration save failed (%lu)\n", GetLastError());
    }
}

/* Persist the config. Called on the UI thread only (manager buttons and
 * device selection). The store writes a complete versioned snapshot and
 * atomically replaces the old file. */
static void ini_save(void)
{
    wchar_t ini[MAX_PATH];
    struct ConfigStore stored;

    config_path(ini);
    config_store_defaults(&stored);
    wcsncpy_s(stored.serial, _countof(stored.serial), g.cfg.serial, _TRUNCATE);
    wcsncpy_s(stored.scrcpy, _countof(stored.scrcpy), g.cfg.scrcpy, _TRUNCATE);
    wcsncpy_s(stored.scrcpy_args, _countof(stored.scrcpy_args),
              g.cfg.scrcpy_args, _TRUNCATE);
    wcsncpy_s(stored.adb, _countof(stored.adb), g.cfg.adb, _TRUNCATE);
    stored.close_on_exit = g.cfg.close_on_exit;
    stored.control = g.cfg.control;
    stored.bitrate = g.cfg.bitrate;
    stored.max_size = g.cfg.max_size;
    stored.max_fps = g.cfg.max_fps;
    stored.turn_screen_off = g.cfg.turn_screen_off;
    stored.stay_awake = g.cfg.stay_awake;
    stored.no_audio = g.cfg.no_audio;
    stored.show_touches = g.cfg.show_touches;
    stored.auto_reconnect = g.cfg.auto_reconnect;
    stored.reconnect_attempts = g.cfg.reconnect_attempts;
    stored.wireless = g.cfg.wireless;
    if (!config_store_save_atomic(ini, &stored)) {
        dbg_log(L"config: atomic save failed (%lu)\n", GetLastError());
    }
}

static UINT wnd_dpi(HWND hwnd)
{
    UINT dpi = GetDpiForWindow(hwnd);
    return dpi ? dpi : 96;
}

/* ------------------------------------------------------------------ */
/* scrcpy process management                                           */

static DWORD find_scrcpy_pid(void)
{
    DWORD pid = 0;
    FILETIME newest = { 0, 0 };
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return 0;
    }
    PROCESSENTRY32W pe;
    ZeroMemory(&pe, sizeof(pe));
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, L"scrcpy.exe") != 0) {
                continue;
            }
            HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,
                                   FALSE, pe.th32ProcessID);
            if (h) {
                FILETIME create, exit_t, kernel_t, user_t;
                if (GetProcessTimes(h, &create, &exit_t, &kernel_t, &user_t)
                        && (pid == 0 || CompareFileTime(&create, &newest) > 0)) {
                    newest = create;
                    pid = pe.th32ProcessID;
                }
                CloseHandle(h);
            } else if (pid == 0) {
                pid = pe.th32ProcessID;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return pid;
}

struct FindWinCtx {
    DWORD pid;
    HWND sdl;
    HWND any;
};

static BOOL CALLBACK enum_windows_cb(HWND h, LPARAM lp)
{
    struct FindWinCtx *c = (struct FindWinCtx *) lp;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != c->pid) {
        return TRUE;
    }
    wchar_t cls[64];
    int n = GetClassNameW(h, cls, 64);
    if (n > 0 && wcscmp(cls, L"SDL_app") == 0) {
        /* Accept even while still hidden: SDL creates the window early but
         * scrcpy only shows it on the first video frame. */
        c->sdl = h;
        return FALSE;
    }
    if (!c->any && IsWindowVisible(h)) {
        c->any = h;
    }
    return TRUE;
}

static HWND find_scrcpy_window(DWORD pid)
{
    struct FindWinCtx c;
    ZeroMemory(&c, sizeof(c));
    c.pid = pid;
    EnumWindows(enum_windows_cb, (LPARAM) &c);
    return c.sdl ? c.sdl : c.any;
}

/* Saturating formatted append (plain swprintf returns -1 on truncation,
 * which would corrupt the running index). */
static void cmd_catf(wchar_t *out, size_t cch, int *n, const wchar_t *fmt, ...)
{
    if (*n < 0 || (size_t) *n >= cch - 1) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    int k = vswprintf(out + *n, cch - (size_t) *n, fmt, ap);
    va_end(ap);
    *n = (k < 0) ? (int) (cch - 1) : *n + k;
}

/* Compose the scrcpy command line: -s <serial> so the session can never
 * silently drift to another device, then the structured options, then the
 * raw scrcpy_args tail (scrcpy applies options in order, so the tail wins
 * and can override anything above). */
static bool build_scrcpy_cmd(wchar_t *cmd, size_t cch, const wchar_t *serial)
{
    int n = 0;
    cmd[0] = L'\0';
    cmd_catf(cmd, cch, &n, L"\"%s\"", g.scrcpyPath);
    if (serial[0]) {
        cmd_catf(cmd, cch, &n, L" -s %s", serial);
    }
    /* Pin MOD=Left-Alt so the toolbar can send instant MOD+key shortcuts to
     * the scrcpy window (see send_scrcpy_shortcut). Skipped if the user
     * already passes --shortcut-mod of their own. */
    bool pinned_mod = (wcsstr(g.cfg.scrcpy_args, L"--shortcut-mod") == NULL);
    if (pinned_mod) {
        cmd_catf(cmd, cch, &n, L" --shortcut-mod=lalt");
    }
    if (g.cfg.max_size > 0) {
        cmd_catf(cmd, cch, &n, L" --max-size=%d", g.cfg.max_size);
    }
    if (g.cfg.bitrate > 0) {
        cmd_catf(cmd, cch, &n, L" --video-bit-rate=%dM", g.cfg.bitrate);
    }
    if (g.cfg.max_fps > 0) {
        cmd_catf(cmd, cch, &n, L" --max-fps=%d", g.cfg.max_fps);
    }
    if (g.cfg.turn_screen_off) {
        cmd_catf(cmd, cch, &n, L" --turn-screen-off");
    }
    if (g.cfg.stay_awake) {
        cmd_catf(cmd, cch, &n, L" --stay-awake");
    }
    if (g.cfg.no_audio) {
        cmd_catf(cmd, cch, &n, L" --no-audio");
    }
    if (g.cfg.show_touches) {
        cmd_catf(cmd, cch, &n, L" --show-touches");
    }
    if (g.cfg.wireless && (!serial[0] || !wcschr(serial, L':'))) {
        /* USB -> WiFi switch; on an ip:port serial it would be redundant */
        cmd_catf(cmd, cch, &n, L" --tcpip");
    }
    if (g.cfg.scrcpy_args[0]) {
        cmd_catf(cmd, cch, &n, L" %s", g.cfg.scrcpy_args);
    }
    return pinned_mod;
}

struct RotationGuard {
    wchar_t adb[MAX_PATH];
    wchar_t serial[128];
    unsigned user;
    int angle;
    DWORD pid;
    HANDLE process;
};

static bool rotation_snapshot(struct RotationGuard *guard, const wchar_t *serial);
static void rotation_watch(const struct RotationGuard *guard, const PROCESS_INFORMATION *pi);

/* Launch a new scrcpy session for `serial`.
 * activate=true: the session becomes the toolbar-controlled one (fields in
 * g.*, hooks installed, hunting started). activate=false: it runs in the
 * background slot for that serial. */
static bool launch_scrcpy_ex(const wchar_t *serial, bool activate)
{
    wchar_t selected[128];
    wcsncpy_s(selected, 128, serial, _TRUNCATE);
    serial = selected;
    wchar_t cmd[1400];
    wchar_t dir[MAX_PATH];
    struct Session *slot = NULL;
    int idx;

    /* slot bookkeeping: one session per serial (resolved before touching
     * the active state below) */
    idx = ses_find(serial);
    if (idx >= 0) {
        HANDLE existing = idx == g_active ? g.hProc : g_ses[idx].hProc;
        if (existing) {
            if (activate && idx != g_active) {
                ses_become_active(idx);
            }
            return true; /* an exit event retires a dead handle before retry */
        }
    }
    if (idx < 0) {
        idx = ses_free_slot();
        if (idx < 0) {
            return false; /* session table full */
        }
        ZeroMemory(&g_ses[idx], sizeof(g_ses[idx]));
        g_ses[idx].used = true;
        wcsncpy(g_ses[idx].serial, serial, 63);
    }
    slot = &g_ses[idx];
    if (slot->hErr) {
        CloseHandle(slot->hErr);
        slot->hErr = NULL;
    }
    if (slot->hProc) {
        CloseHandle(slot->hProc);
        slot->hProc = NULL;
    }

    bool pinned_mod = build_scrcpy_cmd(cmd, 1400, serial);
    dir_of(g.scrcpyPath, dir, MAX_PATH);
    struct RotationGuard rotation;
    bool preserve_rotation = rotation_snapshot(&rotation, serial);

    /* Commit the active-session switch only after CreateProcess succeeds. */
    SECURITY_ATTRIBUTES sa;
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = NULL;
    sa.bInheritHandle = TRUE;
    HANDLE rd = NULL, wr = NULL;
    if (CreatePipe(&rd, &wr, &sa, 0)) {
        SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    } else {
        rd = wr = NULL;
    }
    STARTUPINFOW si = {0};
    PROCESS_INFORMATION pi = {0};
    si.cb = sizeof(si);
    if (wr) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = g.hNul;
        si.hStdError = wr;
    }
    if (!CreateProcessW(NULL, cmd, NULL, NULL, wr != NULL, CREATE_NO_WINDOW,
                        NULL, dir[0] ? dir : NULL, &si, &pi)) {
        DWORD error = GetLastError();
        if (rd) CloseHandle(rd);
        if (wr) CloseHandle(wr);
        if (!slot->pid) ses_free(idx);
        SetLastError(error);
        return false;
    }
    CloseHandle(pi.hThread);
    if (wr) CloseHandle(wr);
    if (preserve_rotation) rotation_watch(&rotation, &pi);

    if (activate) {
        KillTimer(g.hwnd, TIMER_RECONN);
        if (g.hErr) err_drain(g_active < 0 || g_active == idx);
        if (g_active >= 0 && g_active != idx) {
            /* the running active session moves to the background and keeps
             * running; its handles go back to its slot (waited by run_loop) */
            struct Session *cur = &g_ses[g_active];
            cur->hProc = g.hProc;
            cur->hErr = g.hErr;
            cur->target = g.target;
            cur->pid = g.pid;
            cur->gen = g.procGen;
            cur->launchTick = g.launchTick;
            cur->reconnAttempts = g.reconnAttempts;
            cur->reconnPending = g.reconnPending;
            cur->pinned_mod = g.pinned_mod;
            wcsncpy(cur->serial, g.serial, 63);
            cur->serial[63] = L'\0';
            if (cur->reconnPending && !cur->hProc) {
                SetTimer(g.hwnd, TIMER_BG_RECONN, 1500, NULL);
            }
        } else if (g.hProc) {
            /* same session relaunched: retire its previous child */
            CloseHandle(g.hProc);
            g.hProc = NULL;
        }
        g.errBuf[0] = '\0';
        g.errLine[0] = L'\0';
        g.reconnPending = false;
    }

    slot->pid = pi.dwProcessId;
    slot->launchTick = GetTickCount64();
    slot->gen = ++g_genSeq;
    if (!slot->reconnPending) slot->reconnAttempts = 0;
    slot->reconnPending = false;
    slot->pinned_mod = pinned_mod;
    slot->stopRequested = false;
    slot->target = NULL;
    state_session_begin_for_serial(serial, cmd, (uint64_t)slot->launchTick);

    if (activate) {
        g.hErr = rd;
        g.hProc = pi.hProcess;
        g.pid = slot->pid;
        g.launched = true;
        g.attached = false;
        g.pinned_mod = pinned_mod;
        g.scrW = g.scrH = 0;
        g.launchTick = slot->launchTick;
        g.procGen = slot->gen;
        if (idx != g_active) g.reconnAttempts = slot->reconnAttempts;
        g.reconnPending = false;
        wcsncpy(g.serial, serial, 127);
        g.serial[127] = L'\0';
        g_active = idx;
        g.bootLaunch = false;

        /* a brand new process: re-target the window hooks and hunt for the
         * SDL window (the toolbar re-docks when it appears) */
        g.target = NULL;
        hooks_install(g.pid);
        hunting_start();
        meta_spawn();
    } else {
        slot->hErr = rd;
        slot->hProc = pi.hProcess;
    }
    return true;
}

static bool launch_scrcpy(void)
{
    /* USB-to-WiFi reconnect changes the adb serial, not the session slot. */
    if (g_active >= 0 && !g.hProc && g.reconnPending) {
        wcsncpy_s(g_ses[g_active].serial, 64, g.serial, _TRUNCATE);
    }
    return launch_scrcpy_ex(g.serial, true);
}

/* Close scrcpy gracefully (WM_CLOSE -> SDL3 quit-on-last-window-close),
 * pumping messages while waiting: the EVENT_OBJECT_DESTROY callback for the
 * dying window is marshaled to this same thread. Always closes the child we
 * launched (used both for toolbar exit and for switching devices). */
static void close_scrcpy_and_wait(void)
{
    if (!g.launched || !g.hProc) {
        return;
    }
    if (WaitForSingleObject(g.hProc, 0) == WAIT_OBJECT_0) {
        return;
    }
    if (g.target && IsWindow(g.target)) {
        PostMessageW(g.target, WM_CLOSE, 0, 0);
    }
    ULONGLONG deadline = GetTickCount64() + 2000;
    for (;;) {
        if (WaitForSingleObject(g.hProc, 0) == WAIT_OBJECT_0) {
            break;
        }
        if (GetTickCount64() >= deadline) {
            TerminateProcess(g.hProc, 1);
            break;
        }
        DWORD r = MsgWaitForMultipleObjectsEx(1, &g.hProc, 50, QS_ALLINPUT,
                                              MWMO_INPUTAVAILABLE);
        if (r == WAIT_OBJECT_0 + 1) {
            MSG msg;
            while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    /* re-post: the outer loop must still see it */
                    PostQuitMessage((int) msg.wParam);
                    return;
                }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* adb helpers                                                         */

/* Build "<quoted adb>" [-s serial] + formatted tail into out. */
struct AdbWork {
    wchar_t adb[MAX_PATH];
    wchar_t serial[128];
    wchar_t path[MAX_PATH];
    HWND hwnd;
    int scrW, scrH;
    bool settings;
};

static struct AdbWork *adb_work_new(void)
{
    if (g.attached || !g.adbOk || !g.serial[0]) return NULL;
    struct AdbWork *w = calloc(1, sizeof(*w));
    if (w) {
        wcscpy_s(w->adb, MAX_PATH, g.adbPath);
        wcscpy_s(w->serial, 128, g.serial);
        w->hwnd = g.hwnd;
        w->scrW = g.scrW;
        w->scrH = g.scrH;
    }
    return w;
}

static int adb_cmd_fmt(const struct AdbWork *w, wchar_t *out, size_t cch,
                       const wchar_t *tail_fmt, ...)
{
    int n = swprintf(out, cch, L"\"%s\"", w->adb);
    if (n < 0) {
        return 0;
    }
    if (w->serial[0]) {
        int k = swprintf(out + n, cch - (size_t) n, L" -s %s", w->serial);
        if (k < 0) {
            return n;
        }
        n += k;
    }
    if (tail_fmt && tail_fmt[0] == L' ') {
        va_list ap;
        va_start(ap, tail_fmt);
        int k = vswprintf(out + n, cch - (size_t) n, tail_fmt, ap);
        va_end(ap);
        if (k > 0) {
            n += k;
        }
    }
    return n;
}

/* Fire-and-forget adb call; never blocks the UI thread. */
static void adb_spawn(const wchar_t *tail_fmt, ...)
{
    wchar_t cmd[1100];
    wchar_t tail[512];
    va_list ap;

    if (!g.adbOk) {
        return;
    }
    va_start(ap, tail_fmt);
    vswprintf(tail, 512, tail_fmt, ap);
    va_end(ap);

    int n = swprintf(cmd, 1100, L"\"%s\"", g.adbPath);
    if (g.serial[0]) {
        n += swprintf(cmd + n, 1100 - (size_t) n, L" -s %s", g.serial);
    }
    n += swprintf(cmd + n, 1100 - (size_t) n, L"%s", tail);

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    ZeroMemory(&pi, sizeof(pi));
    si.cb = sizeof(si);
    if (g.hNul) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = g.hNul;
        si.hStdError = g.hNul;
        si.hStdInput = NULL;
    }
    /* CREATE_NO_WINDOW only (DETACHED_PROCESS is mutually exclusive). */
    if (CreateProcessW(NULL, cmd, NULL, NULL, g.hNul != NULL, CREATE_NO_WINDOW,
                       NULL, NULL, &si, &pi)) {
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    } else {
        dbg_log(L"adb_spawn: CreateProcessW failed (%lu)", GetLastError());
    }
}

/* Run a command to completion, capturing stdout into a temp file, then
 * reading it back. Callers on the UI thread must use a short deadline. */
static bool capture_sync_cancel(const wchar_t *cmdline, char *out, DWORD cb_out,
                                DWORD timeout_ms, DWORD *exit_code, HANDLE stop)
{
    wchar_t tmp_dir[MAX_PATH];
    wchar_t tmp_file[MAX_PATH];
    SECURITY_ATTRIBUTES sa;
    HANDLE hf;
    DWORD n = GetTempPathW(MAX_PATH, tmp_dir);
    bool ok = false;
    if (out && cb_out) out[0] = '\0';
    if (exit_code) *exit_code = (DWORD)-1;
    if (stop && WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) return false;

    if (!n || n >= MAX_PATH) {
        return false;
    }
    if (!GetTempFileNameW(tmp_dir, L"sd", 0, tmp_file)) {
        return false;
    }
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = NULL;
    sa.bInheritHandle = TRUE;
    hf = CreateFileW(tmp_file, GENERIC_READ | GENERIC_WRITE,
                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &sa,
                     TRUNCATE_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) {
        DeleteFileW(tmp_file);
        return false;
    }

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    ZeroMemory(&pi, sizeof(pi));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = hf;
    si.hStdError = hf;
    si.hStdInput = NULL;

    if (CreateProcessW(NULL, (LPWSTR) cmdline, NULL, NULL, TRUE,
                       CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        HANDLE waits[2] = {pi.hProcess, stop};
        if (WaitForMultipleObjects(stop ? 2 : 1, waits, FALSE, timeout_ms)
                == WAIT_OBJECT_0) {
            DWORD ec = (DWORD) -1;
            ok = GetExitCodeProcess(pi.hProcess, &ec) != FALSE;
            if (exit_code) {
                *exit_code = ec;
            }
        } else {
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, INFINITE);
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    if (ok && out && cb_out > 0) {
        /* Concurrent children may still hold an inherited copy of this handle.
         * Reopening without FILE_SHARE_WRITE used to fail and silently yield
         * an empty device list. Read the original handle and propagate errors. */
        LARGE_INTEGER start;
        start.QuadPart = 0;
        DWORD rd = 0;
        ok = SetFilePointerEx(hf, start, NULL, FILE_BEGIN)
             && ReadFile(hf, out, cb_out - 1, &rd, NULL);
        out[rd] = '\0';
    }
    CloseHandle(hf);
    DeleteFileW(tmp_file);
    return ok;
}

static bool capture_sync(const wchar_t *cmdline, char *out, DWORD cb_out,
                         DWORD timeout_ms, DWORD *exit_code)
{
    return capture_sync_cancel(cmdline, out, cb_out, timeout_ms, exit_code, NULL);
}

static bool rotation_adb(const struct RotationGuard *guard, const wchar_t *script,
                         char *out, DWORD size)
{
    wchar_t cmd[1024];
    DWORD code;
    return swprintf(cmd, _countof(cmd), L"\"%s\" -s \"%s\" shell \"%s\"",
                    guard->adb, guard->serial, script) > 0
           && capture_sync_cancel(cmd, out, size, 900, &code, guard->process)
           && code == 0;
}

static bool rotation_snapshot(struct RotationGuard *guard, const wchar_t *serial)
{
    /* An explicit TCP/IP destination can select a different device. */
    if (!g.adbOk || !serial[0] || wcspbrk(serial, L" \t\r\n\"\\")
            || wcsstr(g.cfg.scrcpy_args, L"--tcpip=")) {
        return false;
    }
    ZeroMemory(guard, sizeof(*guard));
    wcscpy_s(guard->adb, _countof(guard->adb), g.adbPath);
    wcscpy_s(guard->serial, _countof(guard->serial), serial);
    /* One bounded read must finish before scrcpy can create its display. */
    char out[128], version[32], angle[16], mode, extra;
    if (!rotation_adb(guard, L"getprop ro.mi.os.version.name; "
                            L"u=$(am get-current-user); echo $u; "
                            L"settings --user $u get system accelerometer_rotation; "
                            L"settings --user $u get system user_rotation", out, sizeof(out))
            || sscanf_s(out, "%31s %u %c %15s %c", version, (unsigned) sizeof(version),
                        &guard->user, &mode, 1u, angle, (unsigned) sizeof(angle), &extra, 1u) != 4
            || strncmp(version, "OS", 2) != 0 || mode != '0') {
        return false;
    }
    if (strcmp(angle, "null") == 0) {
        guard->angle = -1;
    } else if (angle[0] >= '0' && angle[0] <= '3' && !angle[1]) {
        guard->angle = angle[0] - '0';
    } else {
        return false;
    }
    return true;
}

static bool rotation_restore(const struct RotationGuard *guard)
{
    wchar_t script[512];
    char out[64];
    int n = swprintf(script, _countof(script),
                    L"u=%u; [ x$(am get-current-user) = x$u ] && "
                    L"[ x$(settings --user $u get system accelerometer_rotation) = x1 ] || exit 0; ",
                    guard->user);
    if (guard->angle >= 0) {
        cmd_catf(script, _countof(script), &n,
                 L"settings --user $u put system user_rotation %d && "
                 L"[ x$(settings --user $u get system user_rotation) = x%d ] && ",
                 guard->angle, guard->angle);
    }
    cmd_catf(script, _countof(script), &n,
             L"settings --user $u put system accelerometer_rotation 0 && "
             L"[ x$(settings --user $u get system accelerometer_rotation) = x0 ] && echo restored");
    return rotation_adb(guard, script, out, sizeof(out))
           && (strcmp(out, "restored\n") == 0 || strcmp(out, "restored\r\n") == 0);
}

static unsigned __stdcall rotation_thread(void *arg)
{
    struct RotationGuard *guard = arg;
    ULONGLONG deadline = GetTickCount64() + 20000;
    /* SDL creates the window early and shows it on the first video frame. */
    while (WaitForSingleObject(guard->process, 0) == WAIT_TIMEOUT) {
        HWND window = find_scrcpy_window(guard->pid);
        if (window && IsWindowVisible(window)) {
            /* Allow for a delayed settings update, then leave user changes alone. */
            for (int attempt = 0; attempt < 4; attempt++) {
                if (rotation_restore(guard)
                        || WaitForSingleObject(guard->process, 350) != WAIT_TIMEOUT) break;
            }
            break;
        }
        if (GetTickCount64() >= deadline
                || WaitForSingleObject(guard->process, 100) != WAIT_TIMEOUT) break;
    }
    CloseHandle(guard->process);
    free(guard);
    return 0;
}

static void rotation_watch(const struct RotationGuard *guard, const PROCESS_INFORMATION *pi)
{
    struct RotationGuard *work = malloc(sizeof(*work));
    if (!work) return;
    *work = *guard;
    work->pid = pi->dwProcessId;
    HANDLE self = GetCurrentProcess();
    if (DuplicateHandle(self, pi->hProcess, self, &work->process, SYNCHRONIZE, FALSE, 0)) {
        uintptr_t thread = _beginthreadex(NULL, 0, rotation_thread, work, 0, NULL);
        if (thread) {
            CloseHandle((HANDLE) thread);
            return;
        }
        CloseHandle(work->process);
    }
    free(work);
}

/* Redirect the command's stdout straight into path (raw handle: no CRT
 * text mode in between, so binary output stays byte-exact). */
static bool run_redirect_to_file(const wchar_t *cmdline, const wchar_t *path,
                                 DWORD timeout_ms)
{
    SECURITY_ATTRIBUTES sa;
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = NULL;
    sa.bInheritHandle = TRUE;
    HANDLE hf = CreateFileW(path, GENERIC_WRITE, 0, &sa, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) {
        return false;
    }
    bool ok = false;
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    ZeroMemory(&pi, sizeof(pi));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = hf;
    si.hStdError = g.hNul ? g.hNul : hf;
    si.hStdInput = NULL;
    if (CreateProcessW(NULL, (LPWSTR) cmdline, NULL, NULL, TRUE,
                       CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        if (WaitForSingleObject(pi.hProcess, timeout_ms) == WAIT_OBJECT_0) {
            DWORD ec = 0;
            GetExitCodeProcess(pi.hProcess, &ec);
            ok = (ec == 0);
        } else {
            TerminateProcess(pi.hProcess, 1);
        }
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
    CloseHandle(hf);
    return ok;
}

static bool file_is_png(const wchar_t *path)
{
    unsigned char hdr[8];
    DWORD rd = 0;
    LARGE_INTEGER sz;
    sz.QuadPart = 0;
    HANDLE hf = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                            OPEN_EXISTING, 0, NULL);
    if (hf == INVALID_HANDLE_VALUE) {
        return false;
    }
    GetFileSizeEx(hf, &sz);
    bool ok = sz.QuadPart > 14
        && ReadFile(hf, hdr, 8, &rd, NULL) && rd == 8
        && hdr[0] == 0x89 && hdr[1] == 'P' && hdr[2] == 'N' && hdr[3] == 'G'
        && hdr[4] == 0x0D && hdr[5] == 0x0A && hdr[6] == 0x1A && hdr[7] == 0x0A;
    CloseHandle(hf);
    return ok;
}

static bool make_shot_path(wchar_t *path, size_t cch)
{
    wchar_t prof[MAX_PATH];
    wchar_t dir[MAX_PATH];
    SYSTEMTIME st;

    DWORD n = GetEnvironmentVariableW(L"USERPROFILE", prof, MAX_PATH);
    if (!n || n >= MAX_PATH) {
        return false;
    }
    swprintf(dir, MAX_PATH, L"%s\\Pictures\\scrdock", prof);
    CreateDirectoryW(dir, NULL); /* ignore ERROR_ALREADY_EXISTS */
    GetLocalTime(&st);
    swprintf(path, cch, L"%s\\sd_%04u%02u%02u_%02u%02u%02u.png", dir,
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return true;
}

/* ------------------------------------------------------------------ */
/* worker threads (never touch windows directly; PostMessage back)     */

static bool parse_size_line(const char *buf, int *w, int *h)
{
    const char *p = strstr(buf, "Override size:");
    if (!p) {
        p = strstr(buf, "Physical size:");
    }
    if (!p) {
        return false;
    }
    p = strchr(p, ':');
    if (!p) {
        return false;
    }
    unsigned a = 0, b = 0;
    if (sscanf(p + 1, " %ux%u", &a, &b) == 2 && a && b) {
        *w = (int) a;
        *h = (int) b;
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* device tracking: resident "adb track-devices" reader + metadata      */

static bool dev_online(const wchar_t *serial)
{
    int i;
    if (!g.devList || !serial[0]) {
        return false;
    }
    for (i = 0; i < g.devList->count; i++) {
        if (wcscmp(g.devList->v[i].serial, serial) == 0
                && wcscmp(g.devList->v[i].state, L"device") == 0) {
            return true;
        }
    }
    return false;
}

static int dev_count_online(void)
{
    int i, n = 0;
    if (g.devList) {
        for (i = 0; i < g.devList->count; i++) {
            if (wcscmp(g.devList->v[i].state, L"device") == 0) {
                n++;
            }
        }
    }
    return n;
}

/* ---- scrcpy stderr tail (failure surfacing) ---- */

static void err_append(const char *s, size_t n)
{
    size_t len = strlen(g.errBuf);
    if (len + n >= sizeof(g.errBuf)) {
        size_t drop = len + n + 1 - sizeof(g.errBuf);
        memmove(g.errBuf, g.errBuf + drop, len - drop + 1);
        len = strlen(g.errBuf);
    }
    memcpy(g.errBuf + len, s, n);
    g.errBuf[len + n] = '\0';
}

/* Pump the stderr pipe into the rolling buffer (non-blocking) so a verbose
 * session can never fill the pipe and stall scrcpy; on the final drain the
 * read handle is closed as well. UI thread only. */
static void err_drain(bool final)
{
    if (!g.hErr) {
        return;
    }
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(g.hErr, NULL, 0, NULL, &avail, NULL) || !avail) {
            break;
        }
        char chunk[512];
        DWORD want = avail < sizeof(chunk) ? avail : (DWORD) sizeof(chunk);
        DWORD rd = 0;
        if (!ReadFile(g.hErr, chunk, want, &rd, NULL) || !rd) {
            break;
        }
        err_append(chunk, rd);
    }
    if (final) {
        CloseHandle(g.hErr);
        g.hErr = NULL;
    }
}

/* Background children own stderr pipes too; discard their output regularly
 * so a full pipe cannot stall a session the toolbar is not controlling. */
static void ses_drain_background(void)
{
    for (int i = 0; i < SES_MAX; i++) {
        HANDLE pipe = g_ses[i].hErr;
        if (!pipe || i == g_active) continue;
        DWORD available = 0;
        char chunk[1024];
        for (int reads = 0; reads < 64; reads++) {
            if (!PeekNamedPipe(pipe, NULL, 0, NULL, &available, NULL)
                    || !available) break;
            DWORD read = 0;
            DWORD want = available < sizeof(chunk) ? available : sizeof(chunk);
            if (!ReadFile(pipe, chunk, want, &read, NULL) || !read) break;
        }
    }
}

/* Last "ERROR" line from scrcpy's stderr, else the buffer tail. */
static void err_last_line(wchar_t *out, size_t cch)
{
    const char *base = g.errBuf;
    const char *found = NULL;
    const char *p = g.errBuf;
    while ((p = strstr(p, "ERROR")) != NULL) {
        found = p;
        p += 5;
    }
    if (!found) {
        size_t len = strlen(g.errBuf);
        if (len > 200) {
            base = g.errBuf + len - 200;
        }
        found = base;
    }
    const char *e = strchr(found, '\n');
    size_t n = e ? (size_t) (e - found) : strlen(found);
    if (n > 200) {
        n = 200;
    }
    int w = MultiByteToWideChar(CP_UTF8, 0, found, (int) n, out, (int) cch - 1);
    if (w < 0) {
        w = 0;
    }
    out[w] = L'\0';
    while (w > 0 && (out[w - 1] == L'\r' || out[w - 1] == L'\n'
                     || out[w - 1] == L' ')) {
        out[--w] = L'\0';
    }
}

/* ---- device polling ---- */

/* "adb devices" output lines: "List of devices attached", then one
 * "<serial>\t<state>" per device (state: device/offline/unauthorized/...). */
static bool devlist_parse(const char *text, struct DevList *dl)
{
    /* An empty/partial capture is not an authoritative empty device snapshot. */
    const char marker[] = "List of devices attached";
    if (!text || !text[0]) return false;
    size_t len = strlen(text);
    const char *header = strstr(text, marker);
    if (!header || (header != text && header[-1] != '\n' && header[-1] != '\r')
            || (header[sizeof(marker) - 1] != '\r' && header[sizeof(marker) - 1] != '\n')
            || text[len - 1] != '\n') return false;
    char *dup = _strdup(header + sizeof(marker) - 1);
    if (!dup) {
        return false;
    }
    ZeroMemory(dl, sizeof(*dl));
    char *ctx = NULL;
    char *line = strtok_s(dup, "\r\n", &ctx);
    while (line && dl->count < DEV_MAX) {
        char sp[64], st[16];
        if (sscanf(line, "%63s %15s", sp, st) == 2
                && (strcmp(st, "device") == 0 || strcmp(st, "offline") == 0
                    || strcmp(st, "unauthorized") == 0)) {
            MultiByteToWideChar(CP_ACP, 0, sp, -1,
                                dl->v[dl->count].serial, 64);
            MultiByteToWideChar(CP_ACP, 0, st, -1,
                                dl->v[dl->count].state, 16);
            dl->count++;
        }
        line = strtok_s(NULL, "\r\n", &ctx);
    }
    free(dup);
    return true;
}

/* Poll "adb devices" every 1.5 s and post a fresh DevList when it changed.
 *
 * Why polling instead of "adb track-devices": the CLI output of
 * track-devices has NO framing between snapshots (verified empirically: the
 * initial update is just "serial\tstate\r\n" with no blank-line separator),
 * so a stream parser cannot tell where one snapshot ends. Speaking the adb
 * smart-socket protocol directly would fix that, but a light poll also
 * survives adb-server restarts for free. */
static unsigned __stdcall track_thread(void *arg)
{
    (void) arg;
    struct DevList last;
    bool have_last = false;
    bool stale_posted = false;
    wchar_t cmd[MAX_PATH + 32];
    char buf[2048];
    DWORD ec = 0;

    swprintf(cmd, MAX_PATH + 32, L"\"%s\" devices", g.adbPath);
    for (;;) {
        buf[0] = '\0';
        struct DevList dl;
        if (capture_sync_cancel(cmd, buf, sizeof(buf), 10000, &ec, g.trackStop)
                && ec == 0 && devlist_parse(buf, &dl)) {
            stale_posted = false;
            if (!have_last || memcmp(&last, &dl, sizeof(dl)) != 0) {
                struct DevList *heap_dl = malloc(sizeof(*heap_dl));
                if (heap_dl) {
                    *heap_dl = dl;
                    last = dl;
                    have_last = true;
                    if (!g.hwnd || !PostMessageW(g.hwnd, WM_APP_DEVLIST,
                                                 (WPARAM) heap_dl, 0)) {
                        free(heap_dl);
                    }
                }
            }
        } else if (!stale_posted
                   && (!g.trackStop
                       || WaitForSingleObject(g.trackStop, 0) != WAIT_OBJECT_0)) {
            DWORD error = ec ? ec : GetLastError();
            if (error == 0) error = ERROR_GEN_FAILURE;
            stale_posted = true;
            if (g.hwnd) {
                PostMessageW(g.hwnd, WM_APP_DEVSTALE, (WPARAM)error, 0);
            }
        }
        if (g.trackStop
                && WaitForSingleObject(g.trackStop, 1500) == WAIT_OBJECT_0) {
            break;
        }
    }
    return 0;
}

static void track_start(void)
{
    if (g.trackOn || !g.adbOk || !g.hwnd) {
        return;
    }
    g.trackStop = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!g.trackStop) {
        return;
    }
    uintptr_t th = _beginthreadex(NULL, 0, track_thread, NULL, 0, NULL);
    if (th) {
        g.trackOn = true;
        g.hTrack = (HANDLE) th;
    } else {
        CloseHandle(g.trackStop);
        g.trackStop = NULL;
    }
}

static void track_stop(void)
{
    if (g.trackStop) {
        SetEvent(g.trackStop);
    }
    if (g.hTrack) {
        WaitForSingleObject(g.hTrack, INFINITE);
        CloseHandle(g.hTrack);
        g.hTrack = NULL;
    }
    if (g.trackStop) {
        CloseHandle(g.trackStop);
        g.trackStop = NULL;
    }
    g.trackOn = false;
}

/* ---- device metadata (model / android / battery / wm size) ---- */

struct MetaWork {
    int count;
    wchar_t sel[64];
    wchar_t serials[DEV_MAX][64];
};

static void meta_getprop(const wchar_t *serial, const char *prop,
                         wchar_t *out, size_t cch)
{
    wchar_t cmd[MAX_PATH + 160];
    char buf[256];
    DWORD ec = 0;
    /* %S: narrow string inside a wide format (MSVC wide printf) */
    swprintf(cmd, MAX_PATH + 160, L"\"%s\" -s %s shell getprop %S",
             g.adbPath, serial, prop);
    out[0] = L'\0';
    if (capture_sync(cmd, buf, sizeof(buf), 8000, &ec) && ec == 0) {
        char *e = buf + strlen(buf);
        while (e > buf && (e[-1] == '\r' || e[-1] == '\n' || e[-1] == ' ')) {
            *--e = '\0';
        }
        MultiByteToWideChar(CP_UTF8, 0, buf, -1, out, (int) cch - 1);
    }
}

static int meta_battery(const wchar_t *serial)
{
    wchar_t cmd[MAX_PATH + 96];
    char buf[4096];
    DWORD ec = 0;
    swprintf(cmd, MAX_PATH + 96, L"\"%s\" -s %s shell dumpsys battery",
             g.adbPath, serial);
    if (capture_sync(cmd, buf, sizeof(buf), 8000, &ec)) {
        const char *p = strstr(buf, " level:");
        if (p) {
            int v = atoi(p + 7);
            if (v > 0 && v <= 100) {
                return v;
            }
        }
    }
    return -1;
}

/* wlan address of a USB-connected device: parse "src <ip>" from ip route */
static void meta_ip(const wchar_t *serial, wchar_t *out, size_t cch)
{
    wchar_t cmd[MAX_PATH + 96];
    char buf[1024];
    DWORD ec = 0;
    out[0] = L'\0';
    swprintf(cmd, MAX_PATH + 96, L"\"%s\" -s %s shell ip route",
             g.adbPath, serial);
    if (!capture_sync(cmd, buf, sizeof(buf), 8000, &ec)) {
        return;
    }
    const char *p = strstr(buf, " src ");
    if (!p) {
        return;
    }
    p += 5;
    char ip[24];
    int i = 0;
    while (p[i] && p[i] != ' ' && p[i] != '\r' && p[i] != '\n'
            && i < (int) sizeof(ip) - 1) {
        ip[i] = p[i];
        i++;
    }
    ip[i] = '\0';
    if (i >= 7) { /* shortest "x.x.x.x" */
        MultiByteToWideChar(CP_ACP, 0, ip, -1, out, (int) cch - 1);
    }
}

/* ---- remembered WiFi addresses ([devices] ini section) ---- */

struct WifiMap {
    wchar_t serial[64];      /* USB serial                             */
    wchar_t ip[24];          /* last known wlan address                */
};

static struct WifiMap g_wifiMap[DEV_MAX];

static void wifi_map_load(void)
{
    wchar_t buf[4096];
    wchar_t ini[MAX_PATH];
    swprintf(ini, MAX_PATH, L"%s\\scrdock.ini", g.exeDir);
    if (!file_exists(ini)) {
        return;
    }
    ZeroMemory(buf, sizeof(buf));
    GetPrivateProfileSectionW(L"devices", buf, _countof(buf), ini);
    wchar_t *p = buf;
    int n = 0;
    while (*p && n < DEV_MAX) {
        wchar_t *eq = wcschr(p, L'=');
        if (eq) {
            *eq = L'\0';
            wcsncpy_s(g_wifiMap[n].serial, _countof(g_wifiMap[n].serial),
                      p, _TRUNCATE);
            wcsncpy_s(g_wifiMap[n].ip, _countof(g_wifiMap[n].ip),
                      eq + 1, _TRUNCATE);
            n++;
            *eq = L'=';
        }
        p += wcslen(p) + 1;
    }
}

static void wifi_map_set(const wchar_t *serial, const wchar_t *ip)
{
    int i;
    if (!serial[0] || !ip[0] || wcschr(serial, L':')) {
        return; /* only map USB serials */
    }
    for (i = 0; i < DEV_MAX; i++) {
        if (g_wifiMap[i].serial[0]
                && wcscmp(g_wifiMap[i].serial, serial) == 0) {
            if (wcscmp(g_wifiMap[i].ip, ip) == 0) {
                return;
            }
            wcsncpy(g_wifiMap[i].ip, ip, 23);
            g_wifiMap[i].ip[23] = L'\0';
            break;
        }
        if (!g_wifiMap[i].serial[0]) {
            wcsncpy(g_wifiMap[i].serial, serial, 63);
            g_wifiMap[i].serial[63] = L'\0';
            wcsncpy(g_wifiMap[i].ip, ip, 23);
            g_wifiMap[i].ip[23] = L'\0';
            break;
        }
    }
    wchar_t ini[MAX_PATH];
    swprintf(ini, MAX_PATH, L"%s\\scrdock.ini", g.exeDir);
    WritePrivateProfileStringW(L"devices", serial, ip, ini);
}

static const wchar_t *wifi_ip_of(const wchar_t *serial)
{
    int i;
    for (i = 0; i < DEV_MAX; i++) {
        if (g_wifiMap[i].serial[0]
                && wcscmp(g_wifiMap[i].serial, serial) == 0) {
            return g_wifiMap[i].ip;
        }
    }
    return NULL;
}

static const wchar_t *wifi_serial_of_ip(const wchar_t *ip)
{
    int i;
    if (!ip || !ip[0]) {
        return NULL;
    }
    for (i = 0; i < DEV_MAX; i++) {
        if (g_wifiMap[i].serial[0]
                && wcscmp(g_wifiMap[i].ip, ip) == 0) {
            return g_wifiMap[i].serial;
        }
    }
    return NULL;
}

/* the "ip:port" serial under which this USB device is reachable now */
static const wchar_t *wifi_serial_in_list(const wchar_t *usb_serial)
{
    const wchar_t *ip = wifi_ip_of(usb_serial);
    int i;
    if (!ip || !g.devList) {
        return NULL;
    }
    for (i = 0; i < g.devList->count; i++) {
        struct DevInfo *d = &g.devList->v[i];
        if (wcschr(d->serial, L':') && wcsstr(d->serial, ip)
                && wcscmp(d->state, L"device") == 0) {
            return d->serial;
        }
    }
    return NULL;
}

static bool split_wifi_serial(const wchar_t *serial,
                              wchar_t *ip, size_t ip_cch,
                              unsigned short *port)
{
    const wchar_t *colon;
    unsigned long value;
    size_t len;

    if (!serial || !ip || ip_cch == 0 || !port) {
        return false;
    }
    colon = wcsrchr(serial, L':');
    if (!colon || colon == serial || !colon[1]) {
        return false;
    }
    value = wcstoul(colon + 1, NULL, 10);
    if (value == 0 || value > 65535) {
        return false;
    }
    len = (size_t)(colon - serial);
    if (len >= ip_cch) {
        return false;
    }
    wmemcpy(ip, serial, len);
    ip[len] = L'\0';
    *port = (unsigned short)value;
    return true;
}

static bool state_ids_for_serial(const wchar_t *serial,
                                 wchar_t *device_id, size_t device_id_cch,
                                 wchar_t *connection_id, size_t connection_id_cch)
{
    wchar_t ip[64];
    unsigned short port = 0;
    const wchar_t *usb_serial;
    ScrdockDeviceKind kind;

    if (!serial || !serial[0] || !device_id || !connection_id) {
        return false;
    }
    if (split_wifi_serial(serial, ip, _countof(ip), &port)) {
        usb_serial = wifi_serial_of_ip(ip);
        kind = usb_serial ? SCRDOCK_DEVICE_USB : SCRDOCK_DEVICE_WIFI;
        if (!scrdock_make_device_id(kind, usb_serial, ip,
                                    device_id, device_id_cch)) {
            return false;
        }
        return scrdock_make_connection_id(SCRDOCK_DEVICE_WIFI, NULL, ip,
                                          port, connection_id,
                                          connection_id_cch);
    }
    return scrdock_make_device_id(SCRDOCK_DEVICE_USB, serial, NULL,
                                  device_id, device_id_cch)
        && scrdock_make_connection_id(SCRDOCK_DEVICE_USB, serial, NULL, 0,
                                      connection_id, connection_id_cch);
}

static void state_session_begin_for_serial(const wchar_t *serial,
                                           const wchar_t *command,
                                           uint64_t started_at)
{
    wchar_t device_id[SCRDOCK_STATE_TEXT];
    wchar_t connection_id[SCRDOCK_STATE_TEXT];
    if (!state_ids_for_serial(serial, device_id, _countof(device_id),
                              connection_id, _countof(connection_id))) {
        return;
    }
    if (!scrdock_session_begin(&g.state_sessions, device_id, connection_id,
                               command, started_at)) {
        dbg_log(L"state: duplicate running session for %s\n", device_id);
    }
}

static void state_session_finish_for_serial(const wchar_t *serial,
                                            int exit_code,
                                            uint64_t ended_at)
{
    wchar_t device_id[SCRDOCK_STATE_TEXT];
    wchar_t connection_id[SCRDOCK_STATE_TEXT];
    if (!state_ids_for_serial(serial, device_id, _countof(device_id),
                              connection_id, _countof(connection_id))) {
        return;
    }
    (void)connection_id;
    scrdock_session_finish(&g.state_sessions, device_id, exit_code, ended_at);
}

static unsigned __stdcall meta_thread(void *arg)
{
    struct MetaWork *w = (struct MetaWork *) arg;
    struct DevMetaBatch *mb = calloc(1, sizeof(*mb));
    int i;
    if (mb) {
        wcsncpy_s(mb->selected, 64, w->sel, _TRUNCATE);
        for (i = 0; i < w->count && mb->count < DEV_MAX; i++) {
            struct DevMeta *dm = &mb->v[mb->count];
            wcsncpy(dm->serial, w->serials[i], 63);
            dm->serial[63] = L'\0';
            meta_getprop(dm->serial, "ro.product.model", dm->model, 64);
            meta_getprop(dm->serial, "ro.build.version.release",
                         dm->android, 16);
            dm->battery = meta_battery(dm->serial);
            if (!wcschr(dm->serial, L':')) {
                meta_ip(dm->serial, dm->ip, 20);
            }
            mb->count++;
        }
        if (w->sel[0]) {
            wchar_t cmd[MAX_PATH + 96];
            char buf[512];
            DWORD ec = 0;
            swprintf(cmd, MAX_PATH + 96, L"\"%s\" -s %s shell wm size",
                     g.adbPath, w->sel);
            if (capture_sync(cmd, buf, sizeof(buf), 8000, &ec)) {
                parse_size_line(buf, &mb->scrW, &mb->scrH);
            }
        }
    }
    free(w);
    if (!g.hwnd || !PostMessageW(g.hwnd, WM_APP_DEVMETA, (WPARAM) mb, 0)) {
        free(mb);
    }
    return 0;
}

/* Refresh device metadata (model/version/battery + wm size) off-thread;
 * coalesced: while a fetch runs, one more request is remembered. */
static void meta_spawn(void)
{
    int i;
    if (g.metaBusy) {
        g.metaPending = true;
        return;
    }
    if (!g.devList || !g.adbOk) {
        return;
    }
    struct MetaWork *w = calloc(1, sizeof(*w));
    if (!w) {
        return;
    }
    for (i = 0; i < g.devList->count && w->count < DEV_MAX; i++) {
        if (wcscmp(g.devList->v[i].state, L"device") == 0) {
            wcsncpy(w->serials[w->count], g.devList->v[i].serial, 63);
            w->serials[w->count][63] = L'\0';
            w->count++;
        }
    }
    if (!w->count) {
        free(w);
        return;
    }
    wcsncpy(w->sel, g.serial, 63);
    w->sel[63] = L'\0';
    g.metaBusy = true;
    uintptr_t th = _beginthreadex(NULL, 0, meta_thread, w, 0, NULL);
    if (th) {
        CloseHandle((HANDLE) th);
    } else {
        g.metaBusy = false;
        free(w);
    }
}

/* ------------------------------------------------------------------ */
/* path/version detection ---- */

static unsigned __stdcall detect_thread(void *arg)
{
    (void) arg;
    wchar_t *out = malloc(512 * sizeof(wchar_t));
    if (!out) {
        return 0;
    }
    wchar_t cmd[MAX_PATH + 32];
    char buf[512];
    DWORD ec = 0;
    wchar_t line[128];
    out[0] = L'\0';
    if (file_exists(g.scrcpyPath)) {
        swprintf(cmd, MAX_PATH + 32, L"\"%s\" --version", g.scrcpyPath);
        if (capture_sync(cmd, buf, sizeof(buf), 10000, &ec) && ec == 0) {
            char *nl = strchr(buf, '\n');
            if (nl) {
                *nl = '\0';
            }
            MultiByteToWideChar(CP_UTF8, 0, buf, -1, line, 127);
            swprintf(out + wcslen(out), 512 - wcslen(out),
                     L"scrcpy: %s\r\n", line);
        } else {
            wcscat(out, L"scrcpy: 存在但无法运行\r\n");
        }
    } else {
        wcscat(out, L"scrcpy: 未找到（请设置路径）\r\n");
    }
    if (g.adbPath[0] && file_exists(g.adbPath)) {
        swprintf(cmd, MAX_PATH + 32, L"\"%s\" version", g.adbPath);
        if (capture_sync(cmd, buf, sizeof(buf), 10000, &ec)) {
            char *nl = strchr(buf, '\n');
            if (nl) {
                *nl = '\0';
            }
            MultiByteToWideChar(CP_UTF8, 0, buf, -1, line, 127);
            swprintf(out + wcslen(out), 512 - wcslen(out), L"adb: %s", line);
        }
    } else {
        wcscat(out, L"adb: 未找到");
    }
    if (g.hwnd) {
        PostMessageW(g.hwnd, WM_APP_DETECTED, (WPARAM) out, 0);
    } else {
        free(out);
    }
    return 0;
}

static unsigned __stdcall notif_thread(void *arg)
{
    struct AdbWork *w = arg;
    wchar_t cmd[700];
    char tmp[64];
    DWORD ec = 1;
    adb_cmd_fmt(w, cmd, 700, L" shell cmd statusbar expand-%s",
                w->settings ? L"settings" : L"notifications");
    bool ok = capture_sync(cmd, tmp, sizeof(tmp), 8000, &ec) && ec == 0;
    if (!ok && w->scrW > 0 && w->scrH > 0) {
        /* notifications pull from top-center; control center from top-right */
        int x = w->settings ? (w->scrW * 9) / 10 : w->scrW / 2;
        adb_cmd_fmt(w, cmd, 700, L" shell input swipe %d 1 %d %d 300",
                    x, x, (w->scrH * 2) / 3);
        capture_sync(cmd, tmp, sizeof(tmp), 8000, &ec);
    }
    free(w);
    return 0;
}

static unsigned __stdcall screenshot_thread(void *arg)
{
    struct AdbWork *w = arg;
    const wchar_t *path = w->path;
    bool ok = false;

    if (path[0]) {
        wchar_t cmd[700];
        adb_cmd_fmt(w, cmd, 700, L" exec-out screencap -p");
        ok = run_redirect_to_file(cmd, path, 15000) && file_is_png(path);
        if (!ok) {
            /* Device-side fallback: screencap to /sdcard then pull.
             * "adb pull" writes the file itself, so do NOT redirect its
             * stdout to the same path — capture and discard, then validate. */
            char tmp[128];
            DWORD ec = 1;
            adb_cmd_fmt(w, cmd, 700, L" shell screencap -p /sdcard/scrdock_tmp.png");
            if (capture_sync(cmd, tmp, sizeof(tmp), 10000, &ec) && ec == 0) {
                adb_cmd_fmt(w, cmd, 700, L" pull /sdcard/scrdock_tmp.png \"%s\"", path);
                if (capture_sync(cmd, tmp, sizeof(tmp), 15000, &ec) && ec == 0) {
                    ok = file_is_png(path);
                }
            }
            adb_cmd_fmt(w, cmd, 700, L" shell rm -f /sdcard/scrdock_tmp.png");
            capture_sync(cmd, tmp, sizeof(tmp), 8000, &ec);
        }
    }

    if (!PostMessageW(w->hwnd, WM_APP_SHOTDONE, (WPARAM) ok, (LPARAM) w)) {
        g.shotBusy = false;
        free(w);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* UI: layout, painting, tooltips                                      */

static void ensure_fonts(UINT dpi)
{
    HDC dc = GetDC(g.hwnd);
    if (g.fGlyph) {
        DeleteObject(g.fGlyph);
    }
    if (g.fUi) {
        DeleteObject(g.fUi);
    }
    g.fGlyph = CreateFontW(-MulDiv(18, dpi, 96), 0, 0, 0, FW_NORMAL, 0, 0, 0,
                           DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                           DEFAULT_PITCH | FF_DONTCARE, L"Segoe MDL2 Assets");
    g.fUi = CreateFontW(-MulDiv(11, dpi, 96), 0, 0, 0, FW_NORMAL, 0, 0, 0,
                        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                        CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                        DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    g.glyphsOk = false;
    if (dc && g.fGlyph) {
        HGDIOBJ old = SelectObject(dc, g.fGlyph);
        wchar_t face[64];
        int n = GetTextFaceW(dc, 64, face);
        if (n > 0 && wcscmp(face, L"Segoe MDL2 Assets") == 0) {
            g.glyphsOk = true;
        }
        SelectObject(dc, old);
    }
    if (dc) {
        ReleaseDC(g.hwnd, dc);
    }
}

static void layout_compute(void)
{
    UINT dpi = wnd_dpi(g.hwnd);
    int btn = MulDiv(BTN_SIZE_96, dpi, 96);
    int gap = MulDiv(BTN_GAP_96, dpi, 96);
    int pad = MulDiv(PAD_96, dpi, 96);
    int i;

    g.w = pad * 2 + btn;
    g.h = pad * 2 + ID_COUNT * btn + (ID_COUNT - 1) * gap;

    int y = pad;
    for (i = 0; i < ID_COUNT; i++) {
        g.btnRc[i].left = pad;
        g.btnRc[i].top = y;
        g.btnRc[i].right = pad + btn;
        g.btnRc[i].bottom = y + btn;
        y += btn + gap;
    }
}

static wchar_t g_tipText[MAX_PATH + 40];

/* Window procedure of the self-drawn tooltip popup. */
static LRESULT CALLBACK tip_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            RECT rc;
            GetClientRect(hwnd, &rc);
            HBRUSH bg = CreateSolidBrush(RGB(40, 40, 40));
            FillRect(dc, &rc, bg);
            DeleteObject(bg);
            HPEN pen = CreatePen(PS_SOLID, 1, RGB(90, 90, 90));
            HPEN old_pen = SelectObject(dc, pen);
            HGDIOBJ old_br = SelectObject(dc, GetStockObject(NULL_BRUSH));
            Rectangle(dc, rc.left, rc.top, rc.right - 1, rc.bottom - 1);
            SelectObject(dc, old_br);
            SelectObject(dc, old_pen);
            DeleteObject(pen);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(235, 235, 235));
            HGDIOBJ old_f = SelectObject(dc, g.fUi);
            RECT tr = rc;
            tr.left += 10;
            tr.top += 5;
            tr.right -= 10;
            tr.bottom -= 5;
            DrawTextW(dc, g_tipText, -1, &tr,
                      DT_LEFT | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
            SelectObject(dc, old_f);
            EndPaint(hwnd, &ps);
            return 0;
        }
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void tooltip_window_create(void)
{
    /* Self-drawn tooltip: the common-controls tooltip (TTF_SUBCLASS relays,
     * and even TTM_ADDTOOL on this frameless WS_EX_NOACTIVATE popup) proved
     * unreliable here, so we own the window and the painting. */
    WNDCLASSW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.lpfnWndProc = tip_wndproc;
    wc.hInstance = g_hInst;
    wc.lpszClassName = L"scrdock_tip_cls";
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    RegisterClassW(&wc);

    g.tips = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                             L"scrdock_tip_cls", L"", WS_POPUP,
                             0, 0, 10, 10, g.hwnd, NULL, g_hInst, NULL);
}

static void tip_position(int w, int h)
{
    int x = g.mousePt.x + 14;
    int y = g.mousePt.y + 20;
    HMONITOR mon = MonitorFromPoint(g.mousePt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi;
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(mon, &mi)) {
        if (x + w > mi.rcWork.right) {
            x = mi.rcWork.right - w;
        }
        if (x < mi.rcWork.left) {
            x = mi.rcWork.left;
        }
        if (y + h > mi.rcWork.bottom) {
            y = g.mousePt.y - 20 - h; /* flip above the cursor */
        }
        if (y < mi.rcWork.top) {
            y = mi.rcWork.top;
        }
    }
    SetWindowPos(g.tips, HWND_TOPMOST, x, y, w, h,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

static void tip_show(int i)
{
    if (!g.tips || i < 0) {
        return;
    }
    const wchar_t *txt = ((i == ID_SHOT || i == ID_MGR) && g.tipStatus[0])
        ? g.tipStatus : kBtns[i].tip;
    if (i == ID_PIN) {
        txt = g.pinned ? L"取消窗口置顶" : L"窗口置顶（scrcpy + 工具栏）";
    }
    wcsncpy(g_tipText, txt, MAX_PATH + 39);
    g_tipText[MAX_PATH + 39] = L'\0';

    HDC dc = GetDC(g.tips);
    HGDIOBJ old_f = SelectObject(dc, g.fUi);
    RECT tr = { 0, 0, 0, 0 };
    DrawTextW(dc, g_tipText, -1, &tr, DT_CALCRECT | DT_NOPREFIX);
    SelectObject(dc, old_f);
    ReleaseDC(g.tips, dc);

    int w = (tr.right - tr.left) + 20;
    int h = (tr.bottom - tr.top) + 10;
    tip_position(w, h);
    InvalidateRect(g.tips, NULL, FALSE);
    g.tipShownFor = i;
}

static void tip_hide(void)
{
    if (!g.tips || g.tipShownFor < 0) {
        return;
    }
    ShowWindow(g.tips, SW_HIDE);
    g.tipShownFor = -1;
}

static int hit_test(POINT pt)
{
    int i;
    for (i = 0; i < ID_COUNT; i++) {
        if (pt.x >= g.btnRc[i].left && pt.x < g.btnRc[i].right
                && pt.y >= g.btnRc[i].top && pt.y < g.btnRc[i].bottom) {
            return i;
        }
    }
    return -1;
}

static int hit_test_lparam(LPARAM lp)
{
    POINT pt;
    pt.x = GET_X_LPARAM(lp);
    pt.y = GET_Y_LPARAM(lp);
    return hit_test(pt);
}

static void draw_button(HDC dc, int i)
{
    RECT rc = g.btnRc[i];
    RECT tr = rc;
    COLORREF bg;

    if (g.flashBtn == i) {
        bg = g.flashOk ? RGB(47, 79, 47) : RGB(95, 47, 47);
    } else if (g.pinned && i == ID_PIN) {
        bg = RGB(44, 96, 160);
    } else if (g.pressed == i) {
        bg = RGB(87, 87, 87);
    } else if (g.hover == i) {
        bg = RGB(63, 63, 63);
    } else {
        bg = RGB(43, 43, 43);
    }

    HPEN pen = CreatePen(PS_SOLID, 1, RGB(70, 70, 70));
    HBRUSH br = CreateSolidBrush(bg);
    HPEN old_pen = SelectObject(dc, pen);
    HBRUSH old_br = SelectObject(dc, br);
    RoundRect(dc, rc.left, rc.top, rc.right, rc.bottom, 8, 8);
    SelectObject(dc, old_pen);
    SelectObject(dc, old_br);
    DeleteObject(pen);
    DeleteObject(br);

    bool disabled = !g.adbOk && i != ID_CLOSE && i != ID_MGR;
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, disabled ? RGB(120, 120, 120) : RGB(240, 240, 240));

    const wchar_t *txt;
    if (g.flashBtn == i && g.flashOk && i == ID_SHOT) {
        txt = L"\uE73E"; /* checkmark */
    } else if (g.glyphsOk) {
        txt = kBtns[i].glyph;
    } else {
        txt = kBtns[i].label;
        tr.left -= 6;
        tr.right += 6;
    }
    HGDIOBJ old_font = SelectObject(dc, g.glyphsOk ? g.fGlyph : g.fUi);
    DrawTextW(dc, txt, -1, &tr,
              DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    SelectObject(dc, old_font);
}

static void paint_ui(HWND hwnd)
{
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(hwnd, &ps);
    RECT rc;
    GetClientRect(hwnd, &rc);

    HDC mem = CreateCompatibleDC(hdc);
    HBITMAP bm = mem ? CreateCompatibleBitmap(hdc, rc.right, rc.bottom) : NULL;
    if (!bm) {
        if (mem) DeleteDC(mem);
        EndPaint(hwnd, &ps);
        return;
    }
    HGDIOBJ old_bm = SelectObject(mem, bm);

    HBRUSH bg = CreateSolidBrush(RGB(32, 32, 32));
    FillRect(mem, &rc, bg);
    DeleteObject(bg);

    int i;
    for (i = 0; i < ID_COUNT; i++) {
        draw_button(mem, i);
    }

    BitBlt(hdc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
    SelectObject(mem, old_bm);
    DeleteObject(bm);
    DeleteDC(mem);
    EndPaint(hwnd, &ps);
}

/* ------------------------------------------------------------------ */
/* follow logic (SetWinEventHook + dock math)                          */

static void dock_reposition(bool force)
{
    if (!g.hwnd || g.manual || !g.target || !IsWindow(g.target)) {
        return;
    }
    UINT dpi = wnd_dpi(g.hwnd);
    RECT r;
    if (!GetWindowRect(g.target, &r)) {
        return;
    }
    LONG x = r.right + MulDiv(DOCK_GAP_X96, dpi, 96);
    LONG y = r.top + MulDiv(DOCK_YOFF96, dpi, 96);

    HMONITOR mon = MonitorFromWindow(g.target, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi;
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(mon, &mi)) {
        if (x + g.w > mi.rcWork.right) {
            x = mi.rcWork.right - g.w;
        }
        if (x < mi.rcWork.left) {
            x = mi.rcWork.left;
        }
        if (y < mi.rcWork.top) {
            y = mi.rcWork.top;
        }
        if (y + g.h > mi.rcWork.bottom) {
            y = mi.rcWork.bottom - g.h;
        }
    }
    if (!force && x == g.lastDock.left && y == g.lastDock.top) {
        return;
    }
    g.lastDock.left = x;
    g.lastDock.top = y;
    g.lastDock.right = x + g.w;
    g.lastDock.bottom = y + g.h;
    g.everDocked = true;
    /* insert directly above the scrcpy window (owner) */
    SetWindowPos(g.hwnd, g.target, x, y, 0, 0,
                 SWP_NOACTIVATE | SWP_NOSIZE
                 | SWP_NOSENDCHANGING);
}

/* Toggle HWND_TOPMOST on BOTH the scrcpy window and the toolbar. */
static void apply_pin_state(void)
{
    if (g.target && IsWindow(g.target)) {
        SetWindowPos(g.target, g.pinned ? HWND_TOPMOST : HWND_NOTOPMOST,
                     0, 0, 0, 0, SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE);
    }
    if (g.hwnd) {
        SetWindowPos(g.hwnd, g.pinned ? HWND_TOPMOST : HWND_NOTOPMOST,
                     0, 0, 0, 0, SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE);
    }
}

static void show_scrdock(void)
{
    if (g.hwnd && !g.shown) {
        g.shown = true;
        ShowWindow(g.hwnd, SW_SHOWNOACTIVATE);
    }
}

static void adopt_target(HWND hwnd)
{
    g.target = hwnd;
    KillTimer(g.hwnd, TIMER_HUNT);
    /* Tie our z-order to the scrcpy window (QtScrcpy uses the same idea via
     * Qt::Tool): an owned popup always stays ABOVE its owner — including a
     * fullscreen owner — but sinks with it when unrelated windows cover it,
     * instead of floating above the whole desktop like WS_EX_TOPMOST. */
    SetWindowLongPtrW(g.hwnd, GWLP_HWNDPARENT, (LONG_PTR) hwnd);
    if (g.pinned) {
        apply_pin_state();
    }
    show_scrdock();
    dock_reposition(true);
}

static void hunting_start(void)
{
    g.target = NULL;
    SetTimer(g.hwnd, TIMER_HUNT, 200, NULL);
}

/* Runs on the UI thread only: installed with WINEVENT_OUTOFCONTEXT, the
 * system marshals events into the queue of the thread that called
 * SetWinEventHook, and the callback fires while that thread pumps messages. */
static VOID CALLBACK win_event_cb(HWINEVENTHOOK hook, DWORD ev, HWND hwnd,
                                  LONG id_object, LONG id_child,
                                  DWORD id_event, DWORD time)
{
    (void) hook; (void) id_event; (void) time;

    /* LOCATIONCHANGE also fires for OBJID_CURSOR (every mouse move) and for
     * child objects; filter or this runs thousands of times per minute. */
    if (id_object != OBJID_WINDOW || id_child != CHILDID_SELF) {
        return;
    }

    switch (ev) {
    case EVENT_OBJECT_LOCATIONCHANGE: /* move AND resize */
        if (hwnd == g.target) {
            dock_reposition(false);
        }
        break;
    case EVENT_OBJECT_SHOW: /* hidden SDL window becomes visible (1st frame) */
        if (hwnd == g.target) {
            dock_reposition(true);
        } else if (!g.target) {
            wchar_t cls[64];
            if (GetClassNameW(hwnd, cls, 64) > 0
                    && wcscmp(cls, L"SDL_app") == 0) {
                adopt_target(hwnd);
            }
        }
        break;
    case EVENT_OBJECT_DESTROY:
        if (hwnd == g.target) {
            hunting_start(); /* final exit is decided by the process handle */
        }
        break;
    case EVENT_SYSTEM_MINIMIZESTART:
        if (hwnd == g.target && g.shown) {
            ShowWindow(g.hwnd, SW_HIDE);
        }
        break;
    case EVENT_SYSTEM_MINIMIZEEND:
        if (hwnd == g.target && g.shown) {
            ShowWindow(g.hwnd, SW_SHOWNOACTIVATE);
            dock_reposition(true);
        }
        break;
    default:
        break;
    }
}

static void hooks_install(DWORD pid)
{
    /* 3rd param (hmodWinEventProc) must be NULL for WINEVENT_OUTOFCONTEXT.
     * Contiguous object-event range covers DESTROY/SHOW/HIDE/.../LOCATIONCHANGE.
     * Remove first: relaunching must not leak the previous hook pair. */
    hooks_remove();
    g.hookObj = SetWinEventHook(EVENT_OBJECT_DESTROY,
                                EVENT_OBJECT_LOCATIONCHANGE,
                                NULL, win_event_cb, pid, 0,
                                WINEVENT_OUTOFCONTEXT);
    g.hookSys = SetWinEventHook(EVENT_SYSTEM_MINIMIZESTART,
                                EVENT_SYSTEM_MINIMIZEEND,
                                NULL, win_event_cb, pid, 0,
                                WINEVENT_OUTOFCONTEXT);
}

static void hooks_remove(void)
{
    if (g.hookObj) {
        UnhookWinEvent(g.hookObj);
        g.hookObj = NULL;
    }
    if (g.hookSys) {
        UnhookWinEvent(g.hookSys);
        g.hookSys = NULL;
    }
}

/* ------------------------------------------------------------------ */
/* manager window (设备 / 参数 / 路径)                                  */

#define MGR_W_96 600
#define MGR_H_96 528

enum { MPAGE_DEV, MPAGE_OPT, MPAGE_PATH, MPAGE_COUNT };

enum {
    MID_LV = 1, MID_REFRESH, MID_CONNECT, MID_REMEMBER, MID_DISCONNECT,
    MID_CHK_WIRELESS, MID_WIFI_ED, MID_WIFI_GO, MID_PAIR,
    MID_BITRATE, MID_MAXSIZE, MID_MAXFPS,
    MID_CHK_SCREENOFF, MID_CHK_STAYAWAKE, MID_CHK_NOAUDIO, MID_CHK_TOUCH,
    MID_CHK_RECONN, MID_RECONN_N, MID_CHK_CLOSEEXIT, MID_EXTRA,
    MID_OPT_SAVE,
    MID_SCRCPY_ED, MID_SCRCPY_BR, MID_ADB_ED, MID_ADB_BR,
    MID_DETECT, MID_PATH_SAVE,
    MID_PAIR_ADDR, MID_PAIR_CODE, MID_PAIR_GO, MID_PAIR_QR_REFRESH,
    MID_WIFI_DISCONNECT, MID_WIFI_PORT
};

static struct {
    HWND frame;
    int tabSel;                 /* active page index                      */
    RECT tabRc[MPAGE_COUNT];    /* self-drawn tab strip cells (client)    */
    RECT hdrRc;                 /* self-drawn title bar                   */
    RECT closeRc;               /* self-drawn close cell in the header    */
    HWND page[MPAGE_COUNT];
    HWND lv, refresh, connect, remember, disconnect, status, errview;
    HWND chkWireless, wifiEd, wifiPort, wifiGo, pairBtn, wifiDisconnect;
    HWND bitrate, maxsize, maxfps, chkScreenOff, chkStayAwake, chkNoAudio,
         chkTouch, chkReconn, reconnN, chkCloseExit, extra, optSave;
    HWND scrcpyEd, scrcpyBr, adbEd, adbBr, detect, pathSave, detectOut;
    HBRUSH brBg;                /* page background (dark)                 */
    HBRUSH brEdit;              /* edit background                        */
    HFONT font;                 /* 10.5pt Microsoft YaHei (manager)       */
    HFONT fontB;                /* semibold variant (title/tabs/labels)   */
} m;

/* Uniform 96-dpi control metrics: one height for inputs/checkboxes, one for
 * buttons, a fixed row pitch, and a shared label column. Everything on a
 * page aligns to this grid. */
#define MG_ROW_H_96   30
#define MG_BTN_H_96   32
#define MG_PITCH_96   42
#define MG_LBL_X_96   0
#define MG_LBL_W_96   170
#define MG_CTL_X_96   178

/* 10.5pt (五号) Microsoft YaHei: pixel size = 10.5 * dpi / 72 = 21*dpi/144 */
static HFONT mgr_font_make(bool bold, UINT dpi)
{
    return CreateFontW(-MulDiv(21, dpi, 144), 0, 0, 0,
                       bold ? FW_SEMIBOLD : FW_NORMAL, 0, 0, 0,
                       DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                       CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                       DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei");
}

#define ISCHK(h) ((h) && SendMessageW((h), BM_GETCHECK, 0, 0) == BST_CHECKED)

/* Single-line EDIT ignores EM_SETRECT; center its native client area instead. */
static LRESULT CALLBACK centered_edit_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                           UINT_PTR id, DWORD_PTR data)
{
    (void) data;
    if (msg == WM_NCCALCSIZE) {
        LRESULT result = DefSubclassProc(hwnd, msg, wp, lp);
        RECT *r = wp ? &((NCCALCSIZE_PARAMS *) lp)->rgrc[0] : (RECT *) lp;
        HDC dc = GetDC(hwnd);
        if (!dc) return result;
        HFONT font = (HFONT) SendMessageW(hwnd, WM_GETFONT, 0, 0);
        HGDIOBJ previous = font ? SelectObject(dc, font) : NULL;
        TEXTMETRICW tm;
        if (GetTextMetricsW(dc, &tm)) {
            int spare = (r->bottom - r->top) - tm.tmHeight;
            if (spare > 0) {
                r->top += spare / 2;
                r->bottom -= spare - spare / 2;
            }
        }
        if (previous) SelectObject(dc, previous);
        ReleaseDC(hwnd, dc);
        return result;
    }
    if (msg == WM_NCPAINT) {
        HDC dc = GetWindowDC(hwnd);
        if (!dc) return 0;
        RECT outer, client;
        POINT origin = {0, 0};
        GetWindowRect(hwnd, &outer);
        GetClientRect(hwnd, &client);
        ClientToScreen(hwnd, &origin);
        OffsetRect(&client, origin.x - outer.left, origin.y - outer.top);
        OffsetRect(&outer, -outer.left, -outer.top);
        ExcludeClipRect(dc, client.left, client.top, client.right, client.bottom);
        HBRUSH brush = CreateSolidBrush(RGB(43, 43, 43));
        FillRect(dc, &outer, brush);
        DeleteObject(brush);
        ReleaseDC(hwnd, dc);
        return 0;
    }
    if (msg == WM_SETFONT) {
        LRESULT result = DefSubclassProc(hwnd, msg, wp, lp);
        SetWindowPos(hwnd, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        return result;
    }
    if (msg == WM_NCDESTROY) RemoveWindowSubclass(hwnd, centered_edit_proc, id);
    return DefSubclassProc(hwnd, msg, wp, lp);
}

static HWND mkctl(HWND parent, const wchar_t *cls, DWORD style,
                  const wchar_t *text, int x, int y, int w, int h,
                  int id, UINT dpi)
{
    bool centered = wcscmp(cls, L"EDIT") == 0 && !(style & (ES_MULTILINE | ES_READONLY));
    if (centered) {
        style = (style & ~(DWORD) (ES_CENTER | ES_RIGHT)) | ES_CENTER;
        h = MG_BTN_H_96;
    }
    /* push buttons become owner-drawn (dark theme); checkboxes stay native */
    if (wcscmp(cls, L"BUTTON") == 0 && !(style & BS_AUTOCHECKBOX)) {
        style |= BS_OWNERDRAW;
    }
    HWND ctl = CreateWindowExW(0, cls, text ? text : L"",
                               WS_CHILD | WS_VISIBLE | style,
                               MulDiv(x, dpi, 96), MulDiv(y, dpi, 96),
                               MulDiv(w, dpi, 96), MulDiv(h, dpi, 96),
                               parent, (HMENU) (INT_PTR) id, g_hInst, NULL);
    if (ctl) {
        if (centered) SetWindowSubclass(ctl, centered_edit_proc, 1, 0);
        SendMessageW(ctl, WM_SETFONT,
                     (WPARAM) (m.font ? m.font : g.fUi), TRUE);
    }
    return ctl;
}

/* grid helpers: a label row and a flat edit, both MG_ROW_H_96. Labels use
 * SS_CENTERIMAGE: without it a STATIC draws its text at the TOP of the rect
 * while edits/buttons center theirs — that is the classic "labels sit too
 * high" misalignment. */
static HWND mgr_label(HWND page, UINT dpi, const wchar_t *text,
                      int x, int y, int w)
{
    return mkctl(page, L"STATIC", SS_NOPREFIX | SS_CENTERIMAGE, text,
                 x, y, w, MG_ROW_H_96, 0, dpi);
}

static HWND mgr_edit(HWND page, UINT dpi, const wchar_t *text,
                     int x, int y, int w, DWORD extra, int id)
{
    return mkctl(page, L"EDIT",
                 ES_AUTOHSCROLL | WS_TABSTOP | extra,
                 text, x, y, w, MG_ROW_H_96, id, dpi);
}

static HWND mgr_check(HWND page, UINT dpi, const wchar_t *text,
                      int x, int y, int w, int id)
{
    return mkctl(page, L"BUTTON", BS_AUTOCHECKBOX | WS_TABSTOP,
                 text, x, y, w, MG_ROW_H_96, id, dpi);
}

static HWND mgr_button(HWND page, UINT dpi, const wchar_t *text,
                       int x, int y, int w, int id)
{
    return mkctl(page, L"BUTTON", WS_TABSTOP, text, x, y, w, MG_BTN_H_96,
                 id, dpi);
}

/* ---- dark "floating window" theme, matching the toolbar palette ---- */

/* DWM dark border + rounded corners; the window itself is frameless with a
 * self-drawn header (a dark native title bar keeps near-black caption text
 * on some builds — unusable, so we do not use WS_CAPTION at all). */
static void mgr_dark_titlebar(HWND hwnd)
{
    typedef HRESULT (WINAPI *PFN_DSWA)(HWND, DWORD, LPCVOID, DWORD);
    HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
    if (!dwm) {
        return;
    }
    PFN_DSWA set = (PFN_DSWA) (void *) GetProcAddress(dwm,
                                                      "DwmSetWindowAttribute");
    if (set) {
        BOOL dark = TRUE;
        if (set(hwnd, 20, &dark, sizeof(dark)) != 0) {
            set(hwnd, 19, &dark, sizeof(dark)); /* 1809/1903 attribute id */
        }
        DWORD round = 2; /* DWMWCP_ROUND */
        set(hwnd, 33, &round, sizeof(round));
    }
    FreeLibrary(dwm);
}

/* owner-draw push button: rounded dark cell like the toolbar buttons */
static void draw_dark_button(DRAWITEMSTRUCT *di)
{
    HDC dc = di->hDC;
    RECT rc = di->rcItem;
    bool sel = (di->itemState & ODS_SELECTED) != 0;
    bool dis = (di->itemState & ODS_DISABLED) != 0;
    /* fill the whole item first: the BUTTON class background brush is a
     * light system color and would peek through the rounded corners */
    HBRUSH back = CreateSolidBrush(RGB(32, 32, 32));
    FillRect(dc, &rc, back);
    DeleteObject(back);
    COLORREF bg = dis ? RGB(38, 38, 38) : sel ? RGB(87, 87, 87)
                  : RGB(55, 55, 58);
    HBRUSH br = CreateSolidBrush(bg);
    HPEN pen = CreatePen(PS_SOLID, 1, RGB(80, 80, 80));
    HGDIOBJ old_pen = SelectObject(dc, pen);
    HGDIOBJ old_br = SelectObject(dc, br);
    RoundRect(dc, rc.left, rc.top, rc.right, rc.bottom, 6, 6);
    SelectObject(dc, old_br);
    SelectObject(dc, old_pen);
    DeleteObject(pen);
    DeleteObject(br);
    wchar_t txt[64];
    int n = GetWindowTextW(di->hwndItem, txt, 64);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, dis ? RGB(120, 120, 120) : RGB(240, 240, 240));
    HGDIOBJ old_f = SelectObject(dc, m.font ? m.font : g.fUi);
    DrawTextW(dc, txt, n, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(dc, old_f);
}

/* page container: dark background + dark-color routing for all children */
static LRESULT CALLBACK mgr_page_proc(HWND hwnd, UINT msg, WPARAM wp,
                                      LPARAM lp)
{
    switch (msg) {
    case WM_ERASEBKGND:
        {
            HDC dc = (HDC) wp;
            RECT rc;
            GetClientRect(hwnd, &rc);
            HBRUSH br = m.brBg ? m.brBg : GetStockBrush(BLACK_BRUSH);
            FillRect(dc, &rc, br);
        }
        return 1;
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLOREDIT:
        {
            HDC dc = (HDC) wp;
            bool is_edit = (msg == WM_CTLCOLOREDIT)
                || (GetWindowLongPtrW((HWND) lp, GWL_STYLE) & ES_READONLY);
            SetBkColor(dc, is_edit ? RGB(43, 43, 43) : RGB(32, 32, 32));
            SetTextColor(dc, RGB(230, 230, 230));
            return (LRESULT) (is_edit ? m.brEdit : m.brBg);
        }
    case WM_CTLCOLORBTN:
        /* owner-draw buttons: dark background behind the rounded corners */
        return (LRESULT) (m.brBg ? m.brBg : GetStockBrush(BLACK_BRUSH));
    case WM_DRAWITEM:
        if (wp) { /* control id != 0 */
            draw_dark_button((DRAWITEMSTRUCT *) lp);
            return TRUE;
        }
        break;
    case WM_COMMAND:
    case WM_NOTIFY:
        /* buttons/edits/listview are children of the PAGE; their
         * notifications arrive here and must reach the frame's handler */
        if (m.frame) {
            SendMessageW(m.frame, msg, wp, lp);
        }
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static struct DevMeta *meta_find(const wchar_t *serial)
{
    int i;
    for (i = 0; i < g.devMeta.count; i++) {
        if (wcscmp(g.devMeta.v[i].serial, serial) == 0) {
            return &g.devMeta.v[i];
        }
    }
    return NULL;
}

/* friendlier text for the common adb states */
static const wchar_t *dev_state_text(const wchar_t *state)
{
    if (wcscmp(state, L"device") == 0) {
        return L"在线";
    }
    if (wcscmp(state, L"offline") == 0) {
        return L"离线";
    }
    if (wcscmp(state, L"unauthorized") == 0) {
        return L"待授权";
    }
    return state;
}

static const wchar_t *dev_conn_text(const wchar_t *serial)
{
    if (wcsncmp(serial, L"emulator-", 9) == 0) {
        return L"模拟器";
    }
    if (wcschr(serial, L':')
            || wcsstr(serial, L"._adb-tls-connect._tcp")) {
        return L"网络";
    }
    return L"USB";
}

static int dev_index_of(const wchar_t *serial)
{
    if (g.devList) {
        for (int i = 0; i < g.devList->count; i++) {
            if (wcscmp(g.devList->v[i].serial, serial) == 0) return i;
        }
    }
    return -1;
}

static int mgr_row_of(const wchar_t *serial)
{
    wchar_t current[64];
    for (int i = 0; i < ListView_GetItemCount(m.lv); i++) {
        ListView_GetItemText(m.lv, i, 1, current, 64);
        if (wcscmp(current, serial) == 0) return i;
    }
    return -1;
}

static void mgr_list_changing(bool *changed)
{
    if (!*changed) {
        SendMessageW(m.lv, WM_SETREDRAW, FALSE, 0);
        *changed = true;
    }
}

static void mgr_set_cell(int row, int column, const wchar_t *text, bool *changed)
{
    wchar_t current[128];
    ListView_GetItemText(m.lv, row, column, current, 128);
    if (wcscmp(current, text) != 0) {
        mgr_list_changing(changed);
        ListView_SetItemText(m.lv, row, column, (LPWSTR) text);
    }
}

static void mgr_list_reload(void)
{
    if (!m.lv || !g.devList) {
        return;
    }
    int count = ListView_GetItemCount(m.lv);
    int top = ListView_GetTopIndex(m.lv);
    int scroll = GetScrollPos(m.lv, SB_HORZ);
    RECT top_rect = {0};
    wchar_t top_serial[64] = L"", selected[64] = L"";
    int selected_row = ListView_GetNextItem(m.lv, -1, LVNI_SELECTED);
    if (selected_row >= 0) ListView_GetItemText(m.lv, selected_row, 1, selected, 64);
    if (count && ListView_GetItemRect(m.lv, top, &top_rect, LVIR_BOUNDS)) {
        ListView_GetItemText(m.lv, top, 1, top_serial, 64);
    }
    bool changed = false, structural = false;
    /* Keep existing rows in place; a fresh ADB snapshot may have a different order. */
    for (int row = count - 1; row >= 0; row--) {
        wchar_t serial[64];
        ListView_GetItemText(m.lv, row, 1, serial, 64);
        if (dev_index_of(serial) < 0) {
            mgr_list_changing(&changed);
            ListView_DeleteItem(m.lv, row);
            structural = true;
        }
    }
    for (int i = 0; i < g.devList->count; i++) {
        struct DevInfo *d = &g.devList->v[i];
        struct DevMeta *dm = meta_find(d->serial);
        int row = mgr_row_of(d->serial);
        if (row < 0) {
            LVITEMW it = {0};
            it.mask = LVIF_TEXT;
            it.iItem = ListView_GetItemCount(m.lv);
            it.pszText = (LPWSTR) dev_state_text(d->state);
            mgr_list_changing(&changed);
            row = ListView_InsertItem(m.lv, &it);
            if (row < 0) continue;
            structural = true;
        }
        wchar_t battery[16] = L"—", android[32] = L"—";
        if (dm && dm->android[0]) {
            swprintf(android, 32, L"Android %s", dm->android);
        }
        if (dm && dm->battery >= 0) {
            swprintf(battery, 16, L"%d%%", dm->battery);
        }
        int sx = ses_find(d->serial);
        mgr_set_cell(row, 0, dev_state_text(d->state), &changed);
        mgr_set_cell(row, 1, d->serial, &changed);
        mgr_set_cell(row, 2, dm ? dm->model : L"—", &changed);
        mgr_set_cell(row, 3, android, &changed);
        mgr_set_cell(row, 4, dev_conn_text(d->serial), &changed);
        mgr_set_cell(row, 5, battery, &changed);
        mgr_set_cell(row, 6, sx < 0 ? L"" : (sx == g_active ? L"●当前" : L"●"), &changed);
    }
    if (selected[0] && dev_index_of(selected) < 0) {
        /* Disappearing devices must not redirect the next button click. */
        ListView_SetItemState(m.lv, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
    } else if (count == 0 && g.serial[0]) {
        int row = mgr_row_of(g.serial);
        if (row >= 0) {
            ListView_SetItemState(m.lv, row, LVIS_SELECTED | LVIS_FOCUSED,
                                  LVIS_SELECTED | LVIS_FOCUSED);
        }
    }
    if (changed) {
        SendMessageW(m.lv, WM_SETREDRAW, TRUE, 0);
        if (structural && top_serial[0]) {
            int row = mgr_row_of(top_serial);
            RECT now;
            if (row >= 0 && ListView_GetItemRect(m.lv, row, &now, LVIR_BOUNDS)) {
                ListView_Scroll(m.lv, scroll - GetScrollPos(m.lv, SB_HORZ), now.top - top_rect.top);
            }
        }
        InvalidateRect(m.lv, NULL, FALSE);
    }
}

static void mgr_update_status(void)
{
    if (!m.status) {
        return;
    }
    wchar_t run[320];
    if (g.attached) {
        wcscpy(run, L"附着会话设备未确认，请选择设备并连接");
    } else if (g.hProc) {
        swprintf(run, 320, L"运行中 (pid %lu)", g.pid);
    } else if (g.reconnPending) {
        swprintf(run, 320, L"等待设备上线重连 (%d/%d)",
                 g.reconnAttempts, g.cfg.reconnect_attempts);
    } else if (g.errLine[0]) {
        swprintf(run, 320, L"已退出: %s", g.errLine);
    } else if (g.launched) {
        wcscpy(run, L"已退出");
    } else {
        wcscpy(run, L"未由本工具启动");
    }
    wchar_t txt[560];
    {
        int i, used = 0;
        for (i = 0; i < SES_MAX; i++) {
            if (g_ses[i].used) {
                used++;
            }
        }
        swprintf(txt, 560, L"目标设备: %s   |   会话 %d/%d   |   scrcpy: %s",
                 g.serial[0] ? g.serial : L"（未选择）", used, SES_MAX, run);
    }
    SetWindowTextW(m.status, txt);
    wchar_t tail[1200];
    MultiByteToWideChar(CP_UTF8, 0, g.errBuf, -1, tail, 1199);
    tail[1199] = L'\0';
    if (m.errview) {
        SetWindowTextW(m.errview, tail);
    }
}

static void mgr_refresh(void)
{
    if (!m.frame) {
        return;
    }
    mgr_list_reload();
    mgr_update_status();
}

/* selected list row's serial (true on success) */
static bool mgr_selected_serial(wchar_t *out, size_t cch)
{
    if (!m.lv || !g.devList || !cch) {
        return false;
    }
    int it = ListView_GetNextItem(m.lv, -1, LVNI_SELECTED);
    if (it < 0) {
        return false;
    }
    wchar_t serial[64];
    ListView_GetItemText(m.lv, it, 1, serial, 64);
    if (dev_index_of(serial) < 0 || wcslen(serial) >= cch) return false;
    wcscpy_s(out, cch, serial);
    return true;
}

/* 双击列表项 = 连接该设备（已有会话则切换为活动会话） */
static void mgr_connect_selected(void)
{
    wchar_t serial[64];
    if (!mgr_selected_serial(serial, 64)) {
        return;
    }
    if (ISCHK(m.remember)) {
        wcsncpy(g.cfg.serial, serial, 127);
        g.cfg.serial[127] = L'\0';
    } else {
        g.cfg.serial[0] = L'\0';
    }
    ini_save();

    int idx = ses_find(serial);
    if (idx == g_active && idx >= 0 && g.hProc) {
        wcscpy(g.tipStatus, L"所选设备已是当前会话");
        mgr_refresh();
        return;
    }
    if (idx >= 0 && idx != g_active) {
        ses_become_active(idx); /* running: just switch the toolbar to it */
        if (g_active == idx) {
            swprintf(g.tipStatus, TIP_STATUS_LEN,
                     g.hProc ? L"已切换到 %s" : L"等待设备上线重连: %s", serial);
        } else {
            wcscpy(g.tipStatus, L"切换失败：所选设备的 scrcpy 启动失败");
        }
        mgr_refresh();
        return;
    }
    g.reconnAttempts = 0;
    if (!launch_scrcpy_ex(serial, true)) {
        wcscpy(g.tipStatus, L"启动失败：会话数已达上限（4）或 scrcpy 启动错误");
    } else {
        swprintf(g.tipStatus, TIP_STATUS_LEN, L"已连接 %s", serial);
    }
    mgr_refresh();
}

/* normalize multiline edit content into a single command-line tail */
static void mgr_read_extra(void)
{
    wchar_t buf[600];
    if (!m.extra) {
        return;
    }
    GetWindowTextW(m.extra, buf, 600);
    wchar_t *p = buf;
    while (*p) {
        if (*p == L'\r' || *p == L'\n') {
            *p = L' ';
        }
        p++;
    }
    /* trim trailing spaces */
    p = buf + wcslen(buf);
    while (p > buf && p[-1] == L' ') {
        *--p = L'\0';
    }
    wcsncpy(g.cfg.scrcpy_args, buf, 511);
    g.cfg.scrcpy_args[511] = L'\0';
}

static void mgr_opt_save(void)
{
    wchar_t t[64];
    GetWindowTextW(m.bitrate, t, 64);
    g.cfg.bitrate = _wtoi(t);
    GetWindowTextW(m.maxsize, t, 64);
    g.cfg.max_size = _wtoi(t);
    GetWindowTextW(m.maxfps, t, 64);
    g.cfg.max_fps = _wtoi(t);
    g.cfg.turn_screen_off = ISCHK(m.chkScreenOff);
    g.cfg.stay_awake = ISCHK(m.chkStayAwake);
    g.cfg.no_audio = ISCHK(m.chkNoAudio);
    g.cfg.show_touches = ISCHK(m.chkTouch);
    g.cfg.auto_reconnect = ISCHK(m.chkReconn);
    g.cfg.close_on_exit = ISCHK(m.chkCloseExit);
    GetWindowTextW(m.reconnN, t, 64);
    g.cfg.reconnect_attempts = _wtoi(t);
    if (g.cfg.reconnect_attempts < 1) {
        g.cfg.reconnect_attempts = 1;
    }
    if (g.cfg.reconnect_attempts > 99) {
        g.cfg.reconnect_attempts = 99;
    }
    mgr_read_extra();
    ini_save();
    wcscpy(g.tipStatus, L"参数已保存，下次连接生效");
}

static void mgr_path_save(void)
{
    track_stop(); /* join before mutating paths read by the old poller */
    wchar_t buf[MAX_PATH];
    if (m.scrcpyEd) {
        GetWindowTextW(m.scrcpyEd, buf, MAX_PATH);
        buf[MAX_PATH - 1] = L'\0';
        wchar_t *p = buf + wcslen(buf);
        while (p > buf && p[-1] == L' ') {
            *--p = L'\0';
        }
        wcsncpy(g.cfg.scrcpy, buf, MAX_PATH - 1);
        g.cfg.scrcpy[MAX_PATH - 1] = L'\0';
    }
    if (m.adbEd) {
        GetWindowTextW(m.adbEd, buf, MAX_PATH);
        buf[MAX_PATH - 1] = L'\0';
        wchar_t *p = buf + wcslen(buf);
        while (p > buf && p[-1] == L' ') {
            *--p = L'\0';
        }
        wcsncpy(g.cfg.adb, buf, MAX_PATH - 1);
        g.cfg.adb[MAX_PATH - 1] = L'\0';
    }
    ini_save();

    if (g.cfg.scrcpy[0]) {
        wcsncpy(g.scrcpyPath, g.cfg.scrcpy, MAX_PATH - 1);
        g.scrcpyPath[MAX_PATH - 1] = L'\0';
    } else {
        find_tool(L"scrcpy.exe", NULL, g.scrcpyPath);
    }
    if (g.cfg.adb[0]) {
        wcsncpy(g.adbPath, g.cfg.adb, MAX_PATH - 1);
        g.adbPath[MAX_PATH - 1] = L'\0';
        g.adbOk = file_exists(g.adbPath);
    } else {
        wchar_t scrcpy_dir[MAX_PATH];
        scrcpy_dir[0] = L'\0';
        dir_of(g.scrcpyPath, scrcpy_dir, MAX_PATH);
        g.adbOk = find_tool(L"adb.exe", scrcpy_dir, g.adbPath);
    }

    /* restart the device tracker with the (possibly new) adb */
    track_stop();
    track_start();
    wcscpy(g.tipStatus, L"路径已保存并应用");
}

static void mgr_browse(HWND ctrl)
{
    wchar_t file[MAX_PATH] = L"";
    OPENFILENAMEW ofn;
    ZeroMemory(&ofn, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = m.frame;
    ofn.lpstrFilter = L"程序 (*.exe)\0*.exe\0所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = L"选择程序";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_HIDEREADONLY;
    if (GetOpenFileNameW(&ofn) && ctrl) {
        SetWindowTextW(ctrl, file);
    }
}

static void mgr_add_lv_columns(HWND lv)
{
    struct { const wchar_t *t; int w; } cols[] = {
        { L"状态",   56 },
        { L"序列号", 140 },
        { L"型号",   110 },
        { L"系统",   80 },
        { L"连接",   56 },
        { L"电量",   48 },
        { L"投屏",   56 },
    };
    int i;
    for (i = 0; i < 7; i++) {
        LVCOLUMNW c;
        ZeroMemory(&c, sizeof(c));
        c.mask = LVCF_TEXT | LVCF_WIDTH;
        c.pszText = (LPWSTR) cols[i].t;
        c.cx = MulDiv(cols[i].w, wnd_dpi(m.frame), 96);
        ListView_InsertColumn(lv, i, &c);
    }
}

static void mgr_create_dev_page(HWND page, UINT dpi)
{
    m.lv = mkctl(page, WC_LISTVIEWW,
                 LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS
                 | LVS_NOSORTHEADER | WS_TABSTOP | WS_BORDER,
                 NULL, 0, 0, 560, 220, MID_LV, dpi);
    ListView_SetExtendedListViewStyle(m.lv,
        LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    ListView_SetBkColor(m.lv, RGB(32, 32, 32));
    ListView_SetTextBkColor(m.lv, RGB(32, 32, 32));
    ListView_SetTextColor(m.lv, RGB(235, 235, 235));
    mgr_add_lv_columns(m.lv);

    m.refresh = mgr_button(page, dpi, L"刷新", 0, 232, 64, MID_REFRESH);
    m.connect = mgr_button(page, dpi, L"连接所选", 76, 232, 100,
                           MID_CONNECT);
    m.disconnect = mgr_button(page, dpi, L"断开投屏", 188, 232, 82,
                              MID_DISCONNECT);
    m.wifiDisconnect = mgr_button(page, dpi, L"断开无线", 282, 232, 100,
                                  MID_WIFI_DISCONNECT);
    /* same height as the buttons so the row has one baseline */
    m.remember = mkctl(page, L"BUTTON", BS_AUTOCHECKBOX | WS_TABSTOP,
                       L"记住此设备", 394, 232, 166,
                       MG_BTN_H_96, MID_REMEMBER, dpi);
    SendMessageW(m.remember, BM_SETCHECK,
                 g.cfg.serial[0] ? BST_CHECKED : BST_UNCHECKED, 0);

    /* wireless row: --tcpip toggle / manual adb connect / pairing */
    m.chkWireless = mkctl(page, L"BUTTON", BS_AUTOCHECKBOX | WS_TABSTOP,
                          L"无线(--tcpip)", 0, 276, 118,
                          MG_BTN_H_96, MID_CHK_WIRELESS, dpi);
    SendMessageW(m.chkWireless, BM_SETCHECK,
                 g.cfg.wireless ? BST_CHECKED : BST_UNCHECKED, 0);
    mgr_label(page, dpi, L"IP", 120, 276, 22);
    m.wifiEd = mkctl(page, L"EDIT", ES_AUTOHSCROLL | WS_TABSTOP,
                     L"", 144, 276, 132, MG_BTN_H_96, MID_WIFI_ED, dpi);
    SendMessageW(m.wifiEd, EM_SETCUEBANNER, TRUE, (LPARAM) L"手机 IP 地址");
    SendMessageW(m.wifiEd, EM_SETLIMITTEXT, 63, 0);
    mgr_label(page, dpi, L"端口", 282, 276, 34);
    m.wifiPort = mkctl(page, L"EDIT", ES_NUMBER | ES_AUTOHSCROLL | WS_TABSTOP,
                       L"5555", 318, 276, 62, MG_BTN_H_96, MID_WIFI_PORT, dpi);
    SendMessageW(m.wifiPort, EM_SETLIMITTEXT, 10, 0);
    m.wifiGo = mgr_button(page, dpi, L"连接", 398, 276, 80, MID_WIFI_GO);
    m.pairBtn = mgr_button(page, dpi, L"配对…", 486, 276, 74, MID_PAIR);

    m.status = mkctl(page, L"STATIC", SS_NOPREFIX | SS_CENTERIMAGE, L"",
                     0, 318, 560, 40, 0, dpi);
    m.errview = mkctl(page, L"EDIT",
                      ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY
                      | WS_VSCROLL | WS_TABSTOP,
                      L"", 0, 362, 560, 56, MID_LV + 100, dpi);
}

static void mgr_create_opt_page(HWND page, UINT dpi)
{
    wchar_t t[32];
    int y = 0;
    mgr_label(page, dpi, L"码率 Mbps（0=默认）", MG_LBL_X_96, y, MG_LBL_W_96);
    _itow(g.cfg.bitrate, t, 10);
    m.bitrate = mgr_edit(page, dpi, t, MG_CTL_X_96, y, 80,
                         ES_NUMBER, MID_BITRATE);

    y += MG_PITCH_96;
    mgr_label(page, dpi, L"最大尺寸（0=默认）", MG_LBL_X_96, y, MG_LBL_W_96);
    _itow(g.cfg.max_size, t, 10);
    m.maxsize = mgr_edit(page, dpi, t, MG_CTL_X_96, y, 80,
                         ES_NUMBER, MID_MAXSIZE);

    y += MG_PITCH_96;
    mgr_label(page, dpi, L"最大帧率（0=默认）", MG_LBL_X_96, y, MG_LBL_W_96);
    _itow(g.cfg.max_fps, t, 10);
    m.maxfps = mgr_edit(page, dpi, t, MG_CTL_X_96, y, 80,
                        ES_NUMBER, MID_MAXFPS);

    y += MG_PITCH_96 + 10;
    m.chkScreenOff = mgr_check(page, dpi, L"息屏镜像", 0, y, 130,
                               MID_CHK_SCREENOFF);
    m.chkStayAwake = mgr_check(page, dpi, L"保持唤醒", 140, y, 130,
                               MID_CHK_STAYAWAKE);
    m.chkNoAudio = mgr_check(page, dpi, L"禁用音频", 280, y, 130,
                             MID_CHK_NOAUDIO);
    m.chkTouch = mgr_check(page, dpi, L"显示触摸点", 420, y, 140,
                           MID_CHK_TOUCH);
    SendMessageW(m.chkScreenOff, BM_SETCHECK,
                 g.cfg.turn_screen_off ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(m.chkStayAwake, BM_SETCHECK,
                 g.cfg.stay_awake ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(m.chkNoAudio, BM_SETCHECK,
                 g.cfg.no_audio ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(m.chkTouch, BM_SETCHECK,
                 g.cfg.show_touches ? BST_CHECKED : BST_UNCHECKED, 0);

    y += MG_PITCH_96 + 4;
    m.chkReconn = mgr_check(page, dpi, L"断线自动重连", 0, y, 150,
                            MID_CHK_RECONN);
    SendMessageW(m.chkReconn, BM_SETCHECK,
                 g.cfg.auto_reconnect ? BST_CHECKED : BST_UNCHECKED, 0);
    mgr_label(page, dpi, L"次数", 160, y, 46);
    _itow(g.cfg.reconnect_attempts, t, 10);
    m.reconnN = mgr_edit(page, dpi, t, 212, y, 60, ES_NUMBER, MID_RECONN_N);
    m.chkCloseExit = mgr_check(page, dpi, L"工具栏退出时关闭 scrcpy",
                               284, y, 276, MID_CHK_CLOSEEXIT);
    SendMessageW(m.chkCloseExit, BM_SETCHECK,
                 g.cfg.close_on_exit ? BST_CHECKED : BST_UNCHECKED, 0);

    y += MG_PITCH_96 + 10;
    mgr_label(page, dpi, L"附加参数（追加到命令行末尾，可覆盖以上选项）:",
              0, y, 560);
    y += MG_ROW_H_96 + 6;
    m.extra = mkctl(page, L"EDIT", ES_AUTOHSCROLL | WS_TABSTOP,
                    g.cfg.scrcpy_args, 0, y, 560, MG_BTN_H_96, MID_EXTRA, dpi);

    y += MG_BTN_H_96 + 14;
    m.optSave = mgr_button(page, dpi, L"保存", 0, y, 110, MID_OPT_SAVE);
    y += MG_BTN_H_96 + 8;
    mkctl(page, L"STATIC", SS_NOPREFIX | SS_CENTERIMAGE,
          L"改动保存后于下次连接生效。",
          0, y, 560, 24, 0, dpi);
}

static void mgr_create_path_page(HWND page, UINT dpi)
{
    /* every row here shares one 32px height at the same top, so the label,
     * edit and button boxes line up exactly (one common center line) */
    HWND lbl;
    int y = 0;
    lbl = mkctl(page, L"STATIC", SS_NOPREFIX | SS_CENTERIMAGE,
                L"scrcpy.exe", MG_LBL_X_96, y, 90, MG_BTN_H_96, 0, dpi);
    /* semibold: lowercase Latin reads lighter than CJK at the same size */
    SendMessageW(lbl, WM_SETFONT, (WPARAM) m.fontB, TRUE);
    m.scrcpyEd = mkctl(page, L"EDIT", ES_AUTOHSCROLL | WS_TABSTOP,
                       g.cfg.scrcpy[0] ? g.cfg.scrcpy : g.scrcpyPath,
                       96, y, 398, MG_BTN_H_96, MID_SCRCPY_ED, dpi);
    m.scrcpyBr = mgr_button(page, dpi, L"浏览", 504, y, 56,
                            MID_SCRCPY_BR);

    y += MG_PITCH_96;
    lbl = mkctl(page, L"STATIC", SS_NOPREFIX | SS_CENTERIMAGE,
                L"adb.exe", MG_LBL_X_96, y, 90, MG_BTN_H_96, 0, dpi);
    SendMessageW(lbl, WM_SETFONT, (WPARAM) m.fontB, TRUE);
    m.adbEd = mkctl(page, L"EDIT", ES_AUTOHSCROLL | WS_TABSTOP,
                    g.cfg.adb[0] ? g.cfg.adb : g.adbPath,
                    96, y, 398, MG_BTN_H_96, MID_ADB_ED, dpi);
    m.adbBr = mgr_button(page, dpi, L"浏览", 504, y, 56, MID_ADB_BR);

    y += MG_PITCH_96 + 10;
    m.detect = mgr_button(page, dpi, L"检测版本", 0, y, 110, MID_DETECT);
    m.detectOut = mkctl(page, L"STATIC", SS_NOPREFIX | SS_CENTERIMAGE, L"",
                        122, y, 438, MG_BTN_H_96, 0, dpi);

    y += MG_BTN_H_96 + 16;
    mkctl(page, L"STATIC", SS_NOPREFIX | SS_CENTERIMAGE,
          L"留空 = 自动查找（本工具目录 → scrcpy 目录 → PATH）。\n"
          L"保存后立即生效；更换 adb 会重启设备监测。",
          0, y, 560, 48, 0, dpi);

    y += 44 + 18;
    m.pathSave = mgr_button(page, dpi, L"保存并应用", 0, y, 130,
                            MID_PATH_SAVE);
}

static void mgr_show_page(int idx)
{
    int i;
    for (i = 0; i < MPAGE_COUNT; i++) {
        ShowWindow(m.page[i], i == idx ? SW_SHOW : SW_HIDE);
    }
}
/* ---- adb connect / adb pair / mdns discovery (worker) ---- */

struct WifiWork {
    int mode;                /* 0 = connect, 1 = pair, 2 = discover, 3 = disconnect */
    wchar_t adb[MAX_PATH];   /* snapshot for selected-device disconnect */
    HWND hwnd;
    wchar_t a[80];           /* address (connect: ip[:port], pair: ip:port) */
    wchar_t b[16];           /* pairing code                            */
};

struct WifiResult {
    int pair;                /* 1 = report into the pairing dialog      */
    wchar_t text[256];
    wchar_t addr[80];        /* discovered address (prefills the edit)  */
};

struct MdnsItem {
    char name[128];
    char type[80];
    wchar_t addr[80];
    bool quoted_name;
};

/* Parse "adb mdns services" output robustly from right to left:
 * <name> <type> <ip:port> */
static int mdns_parse_items(const char *buf, struct MdnsItem *items, int max)
{
    if (!buf || !items || max <= 0) return 0;
    char *dup = _strdup(buf);
    if (!dup) return 0;
    int count = 0;
    char *ctx = NULL;
    for (char *line = strtok_s(dup, "\r\n", &ctx); line && count < max;
         line = strtok_s(NULL, "\r\n", &ctx)) {
        while (*line == ' ' || *line == '\t') line++;
        char *end = line + strlen(line);
        while (end > line && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) {
            *--end = '\0';
        }
        if (!*line || strncmp(line, "List of", 7) == 0) continue;

        /* Find endpoint (last token) from the right */
        char *p_end = end;
        while (p_end > line && *(p_end - 1) != ' ' && *(p_end - 1) != '\t') {
            p_end--;
        }
        if (p_end <= line) continue;
        char *endpoint = p_end;
        char *del1 = p_end - 1;
        while (del1 > line && (*del1 == ' ' || *del1 == '\t')) del1--;
        *(del1 + 1) = '\0';

        /* Find service_type (token before endpoint) */
        char *p_type = del1;
        while (p_type > line && *(p_type - 1) != ' ' && *(p_type - 1) != '\t') {
            p_type--;
        }
        if (p_type <= line) continue;
        char *type = p_type;
        char *del2 = p_type - 1;
        while (del2 > line && (*del2 == ' ' || *del2 == '\t')) del2--;
        *(del2 + 1) = '\0';
        char *name = line;
        /* Android QR pairing may advertise a quoted SSID/service name.
         * Normalize presentation quotes before matching the QR's service. */
        size_t name_len = strlen(name);
        bool quoted_name = name_len >= 2 && name[0] == '"' && name[name_len - 1] == '"';
        if (name_len >= 2 && (name[0] == '"' || name[0] == '\'')
                && name[name_len - 1] == name[0]) {
            name[name_len - 1] = '\0';
            name++;
        }

        /* Validate endpoint */
        size_t elen = strlen(endpoint);
        char *colon = strrchr(endpoint, ':');
        if (elen >= 80 || !colon || colon == endpoint || !colon[1]) continue;
        if (strspn(endpoint, "0123456789abcdefABCDEF:.[]") != elen) continue;
        char *tail = NULL;
        long port = strtol(colon + 1, &tail, 10);
        if (*tail || port < 1 || port > 65535) continue;

        wchar_t waddr[80];
        if (!MultiByteToWideChar(CP_ACP, 0, endpoint, -1, waddr, 80)) continue;

        strncpy_s(items[count].name, sizeof(items[count].name), name, _TRUNCATE);
        strncpy_s(items[count].type, sizeof(items[count].type), type, _TRUNCATE);
        wcscpy_s(items[count].addr, 80, waddr);
        items[count].quoted_name = quoted_name;
        count++;
    }
    free(dup);
    return count;
}

static int mdns_parse(const char *buf, wchar_t addrs[][80], int max)
{
    struct MdnsItem items[16];
    int total = mdns_parse_items(buf, items, 16);
    int n = 0;
    for (int i = 0; i < total && n < max; i++) {
        if (strncmp(items[i].type, "_adb-tls-connect", 16) == 0) {
            int j;
            for (j = 0; j < n && wcscmp(addrs[j], items[i].addr) != 0; j++) {}
            if (j == n) {
                wcscpy_s(addrs[n++], 80, items[i].addr);
            }
        }
    }
    return n;
}

static int mdns_parse_pairing(const char *buf, wchar_t addrs[][80], int max)
{
    struct MdnsItem items[16];
    int total = mdns_parse_items(buf, items, 16);
    int n = 0;
    for (int i = 0; i < total && n < max; i++) {
        if (strncmp(items[i].type, "_adb-tls-pairing", 16) == 0) {
            int j;
            for (j = 0; j < n && wcscmp(addrs[j], items[i].addr) != 0; j++) {}
            if (j == n) {
                wcscpy_s(addrs[n++], 80, items[i].addr);
            }
        }
    }
    return n;
}

static bool mdns_find_pairing_target_ex(const char *buf, const char *service_name,
                                        wchar_t *out_addr, size_t out_max, bool *quoted)
{
    struct MdnsItem items[16];
    int total = mdns_parse_items(buf, items, 16);

    /* 1. 优先匹配指定服务实例名 (如 studio-xxxx) */
    if (service_name && service_name[0]) {
        size_t slen = strlen(service_name);
        for (int i = 0; i < total; i++) {
            if (strncmp(items[i].type, "_adb-tls-pairing", 16) == 0) {
                if (_strnicmp(items[i].name, service_name, slen) == 0
                        && (items[i].name[slen] == '\0'
                            || _stricmp(items[i].name + slen, "._adb-tls-pairing._tcp.") == 0
                            || _stricmp(items[i].name + slen, "._adb-tls-pairing._tcp") == 0
                            || _stricmp(items[i].name + slen, "._adb-tls-pairing._tcp.local.") == 0
                            || _stricmp(items[i].name + slen, "._adb-tls-pairing._tcp.local") == 0)) {
                    wcsncpy_s(out_addr, out_max, items[i].addr, _TRUNCATE);
                    if (quoted) *quoted = items[i].quoted_name;
                    return true;
                }
            }
        }
    }

    return false;
}

static bool mdns_find_pairing_target(const char *buf, const char *service_name,
                                     wchar_t *out_addr, size_t out_max)
{
    return mdns_find_pairing_target_ex(buf, service_name, out_addr, out_max, NULL);
}

static bool mdns_same_host(const wchar_t *a, const wchar_t *b)
{
    const wchar_t *pa = wcsrchr(a, L':');
    const wchar_t *pb = wcsrchr(b, L':');
    return pa && pb && pa != a && pb != b && pa - a == pb - b
        && _wcsnicmp(a, b, (size_t)(pa - a)) == 0;
}

static void wifi_append(struct WifiResult *r, const wchar_t *text)
{
    wcsncat_s(r->text, 256, text, _TRUNCATE);
}

static bool wifi_output_connected(const char *output)
{
    for (const char *line = output; line && *line;) {
        if (strncmp(line, "connected to ", 13) == 0
                || strncmp(line, "already connected to ", 21) == 0) return true;
        line = strchr(line, '\n');
        if (line) line++;
    }
    return false;
}

/* mDNS advertises endpoints, not pairing trust. adb connect checks trust. */
static void mdns_discover_and_connect(struct WifiResult *r)
{
    wchar_t cmd[MAX_PATH + 32];
    char buf[4096];
    DWORD ec = 1;
    wchar_t addrs[4][80];
    int n = 0;
    swprintf(cmd, MAX_PATH + 32, L"\"%s\" mdns services", g.adbPath);
    for (int attempt = 0; attempt < 5 && n == 0; attempt++) {
        if (!capture_sync(cmd, buf, sizeof(buf), 8000, &ec) || ec != 0) {
            wifi_append(r, L"\r\nmDNS 查询失败或超时，请手动填地址连接");
            return;
        }
        n = mdns_parse(buf, addrs, 4);
        if (n == 0 && attempt < 4) Sleep(2000);
    }
    if (n == 0) {
        wifi_append(r, L"\r\n未发现设备，请确认无线调试已开启，或手动填地址连接");
        return;
    }
    wcscpy(r->addr, addrs[0]);
    if (n > 1) {
        wifi_append(r, L"\r\n发现多个无线端点，未自动连接；已填入第一项，请核对手机连接地址后点连接");
        return;
    }
    wchar_t ccmd[MAX_PATH + 200];
    char output[512];
    swprintf(ccmd, MAX_PATH + 200, L"\"%s\" connect %s", g.adbPath, addrs[0]);
    int captured = capture_sync(ccmd, output, sizeof(output), 15000, &ec);
    /* Some adb versions report connection failures with exit status zero. */
    int connected = captured && ec == 0 && wifi_output_connected(output);
    wifi_append(r, connected ? L"\r\n已连接 " : L"\r\n自动连接失败，请核对配对状态及地址：");
    wifi_append(r, addrs[0]);
}

static bool wifi_build_address(const wchar_t *host, const wchar_t *port,
                                wchar_t *out, size_t cch)
{
    wchar_t ip[80];
    while (*host == L' ' || *host == L'\t') host++;
    size_t n = wcslen(host);
    while (n && (host[n - 1] == L' ' || host[n - 1] == L'\t')) n--;
    if (!n || n >= 64) return false;
    wmemcpy(ip, host, n);
    ip[n] = L'\0';
    int colons = 0;
    for (size_t i = 0; i < n; i++) {
        wchar_t ch = ip[i];
        if (ch == L':') colons++;
        if (!((ch >= L'0' && ch <= L'9') || (ch >= L'a' && ch <= L'z')
                || (ch >= L'A' && ch <= L'Z') || wcschr(L".-_:%[]", ch))) return false;
    }
    /* A single colon is an accidentally pasted IPv4:port, not an IPv6 host. */
    if (colons == 1) return false;
    bool bracketed = ip[0] == L'[';
    if (bracketed) {
        if (n < 4 || ip[n - 1] != L']' || colons < 2) return false;
        for (size_t i = 1; i < n - 1; i++) if (ip[i] == L'[' || ip[i] == L']') return false;
    } else if (wcschr(ip, L'[') || wcschr(ip, L']')) return false;
    while (*port == L' ' || *port == L'\t') port++;
    unsigned value = 0;
    bool digits = false;
    while (*port >= L'0' && *port <= L'9') {
        digits = true;
        value = value * 10 + (unsigned) (*port++ - L'0');
        if (value > 65535) return false;
    }
    while (*port == L' ' || *port == L'\t') port++;
    if (*port) return false;
    if (!digits) value = 5555;
    if (!value) return false;
    int written = swprintf(out, cch, colons >= 2 && !bracketed ? L"[%s]:%u" : L"%s:%u", ip, value);
    return written > 0 && (size_t) written < cch;
}

static void wifi_fill_address(const wchar_t *address)
{
    const wchar_t *colon = wcsrchr(address, L':');
    if (!colon || colon == address || (size_t) (colon - address) >= 64) return;
    wchar_t host[80], check[100];
    size_t n = (size_t) (colon - address);
    wmemcpy(host, address, n);
    host[n] = L'\0';
    if (!wifi_build_address(host, colon + 1, check, 100)) return;
    if (m.wifiEd) SetWindowTextW(m.wifiEd, host);
    if (m.wifiPort) SetWindowTextW(m.wifiPort, colon + 1);
}

static bool wifi_prepare_disconnect(const wchar_t *serial)
{
    if (!serial || !serial[0]) {
        wcscpy(g.tipStatus, L"请先在设备列表中选中要断开的无线设备");
        return false;
    }
    if (!wcschr(serial, L':') && !wcsstr(serial, L"._adb-tls-connect._tcp")) {
        wcscpy(g.tipStatus, L"所选设备不是无线连接，USB 投屏请使用“断开投屏”");
        return false;
    }
    if (!g.adbOk) {
        wcscpy(g.tipStatus, L"未找到 adb，请先在路径页设置 adb.exe");
        return false;
    }
    /* Cancel this session's retries before adb reports it as offline. */
    if (ses_find(serial) >= 0) ses_disconnect_selected(serial);
    if (g.bootLaunch && wcscmp(g.serial, serial) == 0) g.bootLaunch = false;
    return true;
}

static void wifi_disconnect_run(const struct WifiWork *w, struct WifiResult *r)
{
    wchar_t cmd[MAX_PATH + 200];
    char out[512];
    DWORD ec = (DWORD) -1;
    swprintf(cmd, MAX_PATH + 200, L"\"%s\" disconnect \"%s\"", w->adb, w->a);
    bool ok = capture_sync(cmd, out, sizeof(out), 10000, &ec) && ec == 0;
    if (ok) {
        swprintf(r->text, 256, L"已断开无线连接: %s", w->a);
    } else {
        swprintf(r->text, 256, L"断开无线失败: %s（code %lu），请刷新后重试", w->a, ec);
    }
}

static unsigned __stdcall wifi_cmd_thread(void *arg)
{
    struct WifiWork *w = (struct WifiWork *) arg;
    struct WifiResult *r = calloc(1, sizeof(*r));
    wchar_t cmd[MAX_PATH + 200];
    char out[512];
    DWORD ec = 1;

    if (r && w->mode == 3) {
        wifi_disconnect_run(w, r);
    } else if (r) {
        r->pair = (w->mode == 1);
        if (w->mode == 1) {
            swprintf(cmd, MAX_PATH + 200, L"\"%s\" pair %s %s",
                     g.adbPath, w->a, w->b);
        } else if (w->mode == 2) {
            cmd[0] = L'\0';
        } else {
            swprintf(cmd, MAX_PATH + 200, L"\"%s\" connect %s",
                     g.adbPath, w->a);
        }
        if (cmd[0]
                && capture_sync(cmd, out, sizeof(out), 20000, &ec)) {
            char *nl = strchr(out, '\n');
            if (nl) {
                *nl = '\0';
            }
            char *e = out + strlen(out);
            while (e > out && (e[-1] == '\r' || e[-1] == ' ')) {
                *--e = '\0';
            }
            if (out[0]) {
                MultiByteToWideChar(CP_UTF8, 0, out, -1, r->text, 255);
            }
        }
        if (!r->text[0] && w->mode != 2) {
            wcscpy(r->text, w->mode == 1 ? L"配对指令已执行（无输出）"
                                         : L"连接指令已执行（无输出）");
        }
        /* successful pairing (or an empty address box) → auto-discover:
         * mDNS yields the current connect port, separate from pairing */
        if (w->mode == 2 || (w->mode == 1 && ec == 0)) {
            mdns_discover_and_connect(r);
        }
    }
    HWND hwnd = w->hwnd;
    free(w);
    if (!hwnd || !PostMessageW(hwnd, WM_APP_WIFIDONE, (WPARAM) r, 0)) {
        free(r);
    }
    return 0;
}

static bool wifi_spawn_cmd(int mode, const wchar_t *a, const wchar_t *b)
{
    struct WifiWork *w = calloc(1, sizeof(*w));
    if (!w) {
        return false;
    }
    w->mode = mode;
    w->hwnd = g.hwnd;
    wcscpy_s(w->adb, MAX_PATH, g.adbPath);
    if (a) {
        wcsncpy(w->a, a, 79);
    }
    if (b) {
        wcsncpy(w->b, b, 15);
    }
    uintptr_t th = _beginthreadex(NULL, 0, wifi_cmd_thread, w, 0, NULL);
    if (th) {
        CloseHandle((HANDLE) th);
        return true;
    } else {
        free(w);
        return false;
    }
}

/* ---- wireless pairing mini-dialog (Android 11+ with QR scan) ---- */

enum {
    PAIR_PAGE_QR = 0,
    PAIR_PAGE_MANUAL = 1,
    PAIR_PAGE_COUNT = 2
};

enum {
    QREV_WAITING = 0,
    QREV_FOUND = 1,
    QREV_PAIRING = 2,
    QREV_PAIRED = 3,
    QREV_CONNECTED = 4,
    QREV_FAILED = 5,
    QREV_CONNECTING = 6
};

struct QrWork {
    unsigned gen;
    wchar_t code[16];
    char service[32];
    wchar_t adb[MAX_PATH];
    HWND hwnd;
    HANDLE stop;
};

struct QrEvent {
    unsigned gen;
    int code;
    wchar_t text[160];
};
static unsigned g_qrGeneration;

static struct {
    HWND frame;
    int tabSel;                 /* 0 = 扫码配对, 1 = 手动输入 */
    RECT hdrRc, closeRc;
    RECT tabRc[PAIR_PAGE_COUNT];

    /* 扫码配对组件 */
    uint8_t qrData[qrcodegen_BUFFER_LEN_FOR_VERSION(6)];
    int qrSize;
    wchar_t qrCode[16];
    wchar_t qrService[32];
    RECT qrBox;                 /* 96-dpi: x=120, y=90, w=200, h=200 */
    HWND qrStatus;
    HWND qrRefresh;
    HWND qrTip;
    unsigned qrGen;
    HANDLE qrStop;
    HANDLE hQrThread;

    /* 手动配对组件 */
    HWND lblAddr, edAddr;
    HWND lblCode, edCode;
    HWND go, out, manualTip;
} p;

static void qr_stop(void)
{
    if (p.qrStop) SetEvent(p.qrStop);
    if (p.hQrThread) {
        WaitForSingleObject(p.hQrThread, INFINITE);
        CloseHandle(p.hQrThread);
        p.hQrThread = NULL;
    }
    if (p.qrStop) {
        CloseHandle(p.qrStop);
        p.qrStop = NULL;
    }
    MSG msg;
    while (p.frame && PeekMessageW(&msg, p.frame, WM_APP_QREVENT,
                                   WM_APP_QREVENT, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
            PostQuitMessage((int) msg.wParam);
            break;
        }
        free((void *)msg.lParam);
    }
}

static void qr_post_event(const struct QrWork *w, int code, const wchar_t *text)
{
    if (WaitForSingleObject(w->stop, 0) == WAIT_OBJECT_0) return;
    struct QrEvent *event = calloc(1, sizeof(*event));
    if (!event) return;
    event->gen = w->gen;
    event->code = code;
    wcsncpy_s(event->text, 160, text, _TRUNCATE);
    if (!PostMessageW(w->hwnd, WM_APP_QREVENT, 0, (LPARAM) event)) free(event);
}

static unsigned __stdcall qr_pair_thread(void *arg)
{
    struct QrWork *w = (struct QrWork *) arg;
    wchar_t code[16];
    char service[32];
    wcsncpy_s(code, 16, w->code, _TRUNCATE);
    strncpy_s(service, sizeof(service), w->service, _TRUNCATE);

    wchar_t cmd[MAX_PATH + 32];
    char buf[4096];
    DWORD check_code = 1;
    swprintf(cmd, MAX_PATH + 32, L"\"%s\" mdns check", w->adb);
    if (!capture_sync_cancel(cmd, buf, sizeof(buf), 6000, &check_code, w->stop)
            || check_code != 0) {
        qr_post_event(w, QREV_FAILED, L"ADB mDNS 不可用，请更新 platform-tools 并检查局域网通信");
        goto done;
    }
    swprintf(cmd, MAX_PATH + 32, L"\"%s\" mdns services", w->adb);

    wchar_t pair_addr[80] = { 0 };
    bool quoted_credentials = false;

    /* Keep discovery alive for as long as this QR code is displayed. A fixed
     * timeout left a scannable-looking but inactive code on screen. */
    for (;;) {
        if (WaitForSingleObject(w->stop, 0) == WAIT_OBJECT_0) {
            goto done;
        }
        DWORD ec = 1;
        if (capture_sync_cancel(cmd, buf, sizeof(buf), 6000,
                                &ec, w->stop) && ec == 0) {
            if (mdns_find_pairing_target_ex(buf, service, pair_addr, 80, &quoted_credentials)) {
                break;
            }
        }
        if (WaitForSingleObject(w->stop, 1000) == WAIT_OBJECT_0) goto done;
    }

    if (WaitForSingleObject(w->stop, 0) == WAIT_OBJECT_0) {
        goto done;
    }

    if (!pair_addr[0]) {
        qr_post_event(w, QREV_FAILED, L"等待扫码超时，请点击下方刷新按钮重试");
        goto done;
    }

    wchar_t msg[160];
    swprintf(msg, 160, L"捕获到手机请求 (%s)，正在配对验证…", pair_addr);
    qr_post_event(w, QREV_FOUND, msg);

    /* 自动执行配对 */
    wchar_t pair_cmd[MAX_PATH + 160];
    char out[512] = { 0 };
    DWORD ec = 1;
    /* Some vendor QR parsers wrap both SSID and PSK in literal quotes.
     * Windows command-line quoting must preserve those characters in argv. */
    swprintf(pair_cmd, MAX_PATH + 160,
             quoted_credentials ? L"\"%s\" pair %s \\\"%s\\\"" : L"\"%s\" pair %s %s",
             w->adb, pair_addr, code);
    if (!capture_sync_cancel(pair_cmd, out, sizeof(out), 15000, &ec, w->stop)) {
        qr_post_event(w, QREV_FAILED, L"执行配对指令超时");
        goto done;
    }

    /* 去除首尾空白与换行 */
    char *e = out + strlen(out);
    while (e > out && (e[-1] == '\r' || e[-1] == '\n' || e[-1] == ' ')) {
        *--e = '\0';
    }

    if (ec != 0 || (strstr(out, "Successfully paired") == NULL && strstr(out, "already paired") == NULL)) {
        wchar_t werr[160];
        werr[0] = L'\0';
        if (out[0]) {
            MultiByteToWideChar(CP_UTF8, 0, out, -1, werr, 159);
        }
        if (werr[0]) {
            swprintf(msg, 160, L"配对失败：%s", werr);
        } else {
            swprintf(msg, 160, L"配对失败 (退出码 %lu)", ec);
        }
        qr_post_event(w, QREV_FAILED, msg);
        goto done;
    }

    qr_post_event(w, QREV_CONNECTING, L"配对成功！正在自动发现并连接…");

    /* 稍等 1.5 秒让手机端 _adb-tls-connect 服务就绪 */
    if (WaitForSingleObject(w->stop, 1500) == WAIT_OBJECT_0) goto done;

    /* 提取配对成功的 IP 地址 */
    wchar_t pair_ip[64] = { 0 };
    wcsncpy_s(pair_ip, 64, pair_addr, _TRUNCATE);
    wchar_t *col = wcsrchr(pair_ip, L':');
    if (col) *col = L'\0';

    /* Discovery may contain stale ports for this phone. Try each matching
     * endpoint and rediscover after failures, keeping connection work bounded. */
    wchar_t conn_addr[80] = { 0 };
    bool connected = false;
    int connect_attempts = 0;
    for (int i = 0; i < 12 && connect_attempts < 6; i++) {
        if (WaitForSingleObject(w->stop, 0) == WAIT_OBJECT_0) goto done;
        DWORD ec2 = 1;
        if (capture_sync_cancel(cmd, buf, sizeof(buf), 6000, &ec2, w->stop) && ec2 == 0) {
            struct MdnsItem items[16];
            int n_items = mdns_parse_items(buf, items, 16);
            for (int j = 0; j < n_items && connect_attempts < 6; j++) {
                if (strncmp(items[j].type, "_adb-tls-connect", 16) != 0
                        || !mdns_same_host(items[j].addr, pair_addr)) continue;
                bool duplicate = false;
                for (int k = 0; k < j; k++) {
                    if (wcscmp(items[k].addr, items[j].addr) == 0
                            && strncmp(items[k].type, "_adb-tls-connect", 16) == 0) {
                        duplicate = true;
                        break;
                    }
                }
                if (duplicate) continue;
                wcsncpy_s(conn_addr, 80, items[j].addr, _TRUNCATE);
                swprintf(msg, 160, L"配对成功，正在连接 %s…", conn_addr);
                qr_post_event(w, QREV_CONNECTING, msg);

                wchar_t ccmd[MAX_PATH + 160];
                char cout[512] = { 0 };
                DWORD ec3 = 1;
                swprintf(ccmd, MAX_PATH + 160, L"\"%s\" connect %s", w->adb, conn_addr);
                connect_attempts++;
                bool captured = capture_sync_cancel(ccmd, cout, sizeof(cout), 5000, &ec3, w->stop);
                connected = captured && ec3 == 0 && wifi_output_connected(cout);
                if (connected) break;
            }
        }
        if (connected || connect_attempts >= 6) break;
        if (WaitForSingleObject(w->stop, 1000) == WAIT_OBJECT_0) goto done;
    }

    if (connected) {
        swprintf(msg, 160, L"配对并连接成功！(%s)", conn_addr);
        qr_post_event(w, QREV_CONNECTED, msg);
    } else if (conn_addr[0]) {
        swprintf(msg, 160, L"配对成功，但连接 %s 失败\n请核对手机无线调试的连接端口后重试", conn_addr);
        qr_post_event(w, QREV_PAIRED, msg);
    } else {
        swprintf(msg, 160, L"配对成功，但未发现 %s 的连接服务\n请在管理页按手机显示的 IP 和端口连接", pair_ip[0] ? pair_ip : L"手机");
        qr_post_event(w, QREV_PAIRED, msg);
    }

done:
    SecureZeroMemory(w->code, sizeof(w->code));
    free(w);
    return 0;
}

static bool qr_encode_credentials(const char *service, const char *code)
{
    char payload[128];
    int length = snprintf(payload, sizeof(payload), "WIFI:T:ADB;S:%s;P:%s;;", service, code);
    uint8_t temp[qrcodegen_BUFFER_LEN_FOR_VERSION(6)];
    bool ok = length > 0 && length < (int) sizeof(payload)
        && qrcodegen_encodeText(payload, temp, p.qrData, qrcodegen_Ecc_LOW,
                               qrcodegen_VERSION_MIN, 6, qrcodegen_Mask_AUTO, true);
    p.qrSize = ok ? qrcodegen_getSize(p.qrData) : 0;
    return ok;
}

static void qr_generate(void)
{
    qr_stop();
    p.qrGen = ++g_qrGeneration;

    /* 生成 6 位随机数字密码和服务名 (采用 Android Studio 标准 studio- 前缀) */
    HCRYPTPROV provider = 0;
    unsigned random[3];
    bool random_ok = CryptAcquireContextW(&provider, NULL, NULL, PROV_RSA_FULL,
                                          CRYPT_VERIFYCONTEXT) != FALSE;
    if (random_ok) {
        random_ok = CryptGenRandom(provider, sizeof(random), (BYTE *)random) != FALSE;
        CryptReleaseContext(provider, 0);
    }
    if (!random_ok) {
        p.qrSize = 0;
        SetWindowTextW(p.qrStatus, L"生成配对凭据失败，请重试");
        InvalidateRect(p.frame, NULL, FALSE);
        return;
    }
    unsigned code_num = 100000 + (random[0] % 900000);
    char code_a[16];
    char serv_a[32];
    snprintf(code_a, sizeof(code_a), "%06u", code_num);
    snprintf(serv_a, sizeof(serv_a), "studio-%08x%08x", random[1], random[2]);
    MultiByteToWideChar(CP_UTF8, 0, code_a, -1, p.qrCode, 16);
    MultiByteToWideChar(CP_UTF8, 0, serv_a, -1, p.qrService, 32);

    if (!qr_encode_credentials(serv_a, code_a)) {
        SetWindowTextW(p.qrStatus, L"生成二维码失败，请重试");
        InvalidateRect(p.frame, NULL, FALSE);
        return;
    }

    if (p.qrStatus && IsWindow(p.qrStatus)) {
        wchar_t tip[160];
        wcscpy_s(tip, 160, L"等待扫码：二维码在此窗口打开期间持续有效\n请用手机【无线调试 → 使用二维码配对设备】扫码");
        SetWindowTextW(p.qrStatus, tip);
    }

    if (p.frame && IsWindow(p.frame)) {
        InvalidateRect(p.frame, NULL, FALSE);
    }

    struct QrWork *w = malloc(sizeof(*w));
    if (w) {
        p.qrStop = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (!p.qrStop) {
            free(w);
            SetWindowTextW(p.qrStatus, L"创建配对任务失败，请重试");
            return;
        }
        w->gen = p.qrGen;
        w->stop = p.qrStop;
        w->hwnd = p.frame;
        wcscpy_s(w->adb, MAX_PATH, g.adbPath);
        wcsncpy_s(w->code, 16, p.qrCode, _TRUNCATE);
        strncpy_s(w->service, sizeof(w->service), serv_a, _TRUNCATE);
        uintptr_t th = _beginthreadex(NULL, 0, qr_pair_thread, w, 0, NULL);
        if (th) {
            p.hQrThread = (HANDLE) th;
        } else {
            free(w);
            qr_stop();
            SetWindowTextW(p.qrStatus, L"启动配对任务失败，请重试");
        }
    } else {
        SetWindowTextW(p.qrStatus, L"创建配对任务失败，请重试");
    }
}

static void pair_show_page(int page)
{
    p.tabSel = page;
    bool is_qr = (page == PAIR_PAGE_QR);
    int show_qr = is_qr ? SW_SHOW : SW_HIDE;
    int show_man = is_qr ? SW_HIDE : SW_SHOW;

    if (p.qrStatus) ShowWindow(p.qrStatus, show_qr);
    if (p.qrRefresh) ShowWindow(p.qrRefresh, show_qr);
    if (p.qrTip) ShowWindow(p.qrTip, show_qr);

    if (p.lblAddr) ShowWindow(p.lblAddr, show_man);
    if (p.edAddr) ShowWindow(p.edAddr, show_man);
    if (p.lblCode) ShowWindow(p.lblCode, show_man);
    if (p.edCode) ShowWindow(p.edCode, show_man);
    if (p.go) ShowWindow(p.go, show_man);
    if (p.out) ShowWindow(p.out, show_man);
    if (p.manualTip) ShowWindow(p.manualTip, show_man);

    if (is_qr && p.qrSize == 0) {
        qr_generate();
    }
    if (p.frame && IsWindow(p.frame)) {
        InvalidateRect(p.frame, NULL, TRUE);
    }
}

static void draw_qrcode_box(HDC dc, const RECT *box, const uint8_t *qrcode, int qrsize)
{
    HBRUSH bg_br = CreateSolidBrush(RGB(40, 40, 43));
    HPEN border_pen = CreatePen(PS_SOLID, 1, RGB(70, 70, 75));
    HGDIOBJ old_p = SelectObject(dc, border_pen);
    HGDIOBJ old_b = SelectObject(dc, bg_br);
    RoundRect(dc, box->left, box->top, box->right, box->bottom, 10, 10);
    SelectObject(dc, old_b);
    SelectObject(dc, old_p);
    DeleteObject(border_pen);
    DeleteObject(bg_br);

    if (!qrcode || qrsize <= 0) {
        return;
    }

    int margin = 8;
    int avail_w = (box->right - box->left) - margin * 2;
    int avail_h = (box->bottom - box->top) - margin * 2;
    int side = avail_w < avail_h ? avail_w : avail_h;

    int qz = 4; // quiet zone 4 modules (standard QR specification)
    int total_cells = qrsize + qz * 2;
    int cell_size = side / total_cells;
    if (cell_size < 1) cell_size = 1;
    int card_size = cell_size * total_cells;

    int qr_x = box->left + ((box->right - box->left) - card_size) / 2;
    int qr_y = box->top + ((box->bottom - box->top) - card_size) / 2;

    RECT card_rc = { qr_x, qr_y, qr_x + card_size, qr_y + card_size };
    HBRUSH white_br = CreateSolidBrush(RGB(255, 255, 255));
    FillRect(dc, &card_rc, white_br);
    DeleteObject(white_br);

    HBRUSH black_br = CreateSolidBrush(RGB(0, 0, 0));
    for (int y = 0; y < qrsize; y++) {
        for (int x = 0; x < qrsize; x++) {
            if (qrcodegen_getModule(qrcode, x, y)) {
                RECT r = {
                    qr_x + (x + qz) * cell_size,
                    qr_y + (y + qz) * cell_size,
                    qr_x + (x + qz + 1) * cell_size,
                    qr_y + (y + qz + 1) * cell_size
                };
                FillRect(dc, &r, black_br);
            }
        }
    }
    DeleteObject(black_br);
}

static void pair_paint(HWND hwnd, HDC dc)
{
    RECT rc;
    UINT dpi = wnd_dpi(hwnd);
    GetClientRect(hwnd, &rc);

    /* header */
    RECT hdr = { 0, 0, rc.right, MulDiv(42, dpi, 96) };
    p.hdrRc = hdr;
    p.closeRc.left = rc.right - MulDiv(46, dpi, 96);
    p.closeRc.top = MulDiv(7, dpi, 96);
    p.closeRc.right = rc.right - MulDiv(10, dpi, 96);
    p.closeRc.bottom = MulDiv(37, dpi, 96);

    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(235, 235, 235));
    HGDIOBJ old_f = SelectObject(dc, m.fontB ? m.fontB : g.fUi);
    RECT tr = hdr;
    tr.left += MulDiv(16, dpi, 96);
    DrawTextW(dc, L"无线配对（Android 11+）", -1, &tr,
              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    /* close button */
    HBRUSH br = CreateSolidBrush(RGB(43, 43, 43));
    HPEN pen = CreatePen(PS_SOLID, 1, RGB(70, 70, 70));
    HGDIOBJ op = SelectObject(dc, pen);
    HGDIOBJ ob = SelectObject(dc, br);
    RoundRect(dc, p.closeRc.left, p.closeRc.top,
              p.closeRc.right, p.closeRc.bottom, 6, 6);
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(pen);
    DeleteObject(br);
    if (g.glyphsOk) {
        SelectObject(dc, g.fGlyph);
        DrawTextW(dc, L"\uE8BB", -1, &p.closeRc,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    } else {
        DrawTextW(dc, L"X", -1, &p.closeRc,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }

    /* Tab buttons (扫码配对 / 手动配对) */
    static const wchar_t *kTabNames[PAIR_PAGE_COUNT] = { L"扫码配对", L"手动配对" };
    for (int i = 0; i < PAIR_PAGE_COUNT; i++) {
        RECT trc = p.tabRc[i];
        bool active = (i == p.tabSel);
        HBRUSH tbr = CreateSolidBrush(active ? RGB(44, 96, 160) : RGB(43, 43, 43));
        HPEN tpen = CreatePen(PS_SOLID, 1, active ? RGB(70, 120, 180) : RGB(70, 70, 70));
        HGDIOBJ top = SelectObject(dc, tpen);
        HGDIOBJ tob = SelectObject(dc, tbr);
        RoundRect(dc, trc.left, trc.top, trc.right, trc.bottom, 6, 6);
        SelectObject(dc, tob);
        SelectObject(dc, top);
        DeleteObject(tpen);
        DeleteObject(tbr);
        SetTextColor(dc, RGB(240, 240, 240));
        SelectObject(dc, m.font ? m.font : g.fUi);
        DrawTextW(dc, kTabNames[i], -1, &trc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }

    /* 扫码模式下自绘二维码 */
    if (p.tabSel == PAIR_PAGE_QR) {
        draw_qrcode_box(dc, &p.qrBox, p.qrData, p.qrSize);
    }

    SelectObject(dc, old_f);
}

static LRESULT CALLBACK pair_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_ERASEBKGND:
        {
            HDC dc = (HDC) wp;
            RECT rc;
            GetClientRect(hwnd, &rc);
            HBRUSH br = CreateSolidBrush(RGB(32, 32, 32));
            FillRect(dc, &rc, br);
            DeleteObject(br);
        }
        return 1;
    case WM_PAINT:
        {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            pair_paint(hwnd, dc);
            EndPaint(hwnd, &ps);
            return 0;
        }
    case WM_NCHITTEST:
        {
            POINT pt;
            pt.x = GET_X_LPARAM(lp);
            pt.y = GET_Y_LPARAM(lp);
            ScreenToClient(hwnd, &pt);
            if (PtInRect(&p.closeRc, pt)) {
                return HTCLIENT;
            }
            if (PtInRect(&p.hdrRc, pt)) {
                return HTCAPTION;
            }
        }
        break;
    case WM_LBUTTONDOWN:
        {
            POINT pt;
            pt.x = GET_X_LPARAM(lp);
            pt.y = GET_Y_LPARAM(lp);
            if (PtInRect(&p.closeRc, pt)) {
                DestroyWindow(hwnd);
                return 0;
            }
            for (int i = 0; i < PAIR_PAGE_COUNT; i++) {
                if (PtInRect(&p.tabRc[i], pt)) {
                    pair_show_page(i);
                    return 0;
                }
            }
        }
        return 0;
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLOREDIT:
        {
            HDC dc = (HDC) wp;
            bool is_edit = (msg == WM_CTLCOLOREDIT)
                || (GetWindowLongPtrW((HWND) lp, GWL_STYLE) & ES_READONLY);
            SetBkColor(dc, is_edit ? RGB(43, 43, 43) : RGB(32, 32, 32));
            SetTextColor(dc, RGB(230, 230, 230));
            return (LRESULT) (is_edit ? m.brEdit : m.brBg);
        }
    case WM_CTLCOLORBTN:
        return (LRESULT) (m.brBg ? m.brBg : GetStockBrush(BLACK_BRUSH));
    case WM_DRAWITEM:
        if (wp) {
            draw_dark_button((DRAWITEMSTRUCT *) lp);
            return TRUE;
        }
        break;
    case WM_COMMAND:
        if (LOWORD(wp) == MID_PAIR_QR_REFRESH) {
            qr_generate();
            return 0;
        }
        if (LOWORD(wp) == MID_PAIR_GO) {
            wchar_t a[80], c[16];
            GetWindowTextW(p.edAddr, a, 80);
            GetWindowTextW(p.edCode, c, 16);
            /* trim spaces */
            wchar_t *e = a + wcslen(a);
            while (e > a && e[-1] == L' ') {
                *--e = L'\0';
            }
            e = c + wcslen(c);
            while (e > c && e[-1] == L' ') {
                *--e = L'\0';
            }
            if (!a[0] || !c[0]) {
                SetWindowTextW(p.out,
                               L"请输入 手机\"无线调试\"页面显示的 ip:端口 和配对码");
                return 0;
            }
            SetWindowTextW(p.out, L"配对中…");
            wifi_spawn_cmd(1, a, c);
            return 0;
        }
        return 0;
    case WM_APP_QREVENT:
        {
            struct QrEvent *event = (struct QrEvent *) lp;
            if (event && event->gen == p.qrGen) {
                if (p.qrStatus && IsWindow(p.qrStatus)) {
                    SetWindowTextW(p.qrStatus, event->text);
                }
                if (event->code == QREV_CONNECTED || event->code == QREV_PAIRED) {
                    meta_spawn();
                    mgr_refresh();
                    if (m.status && IsWindow(m.status)) {
                        SetWindowTextW(m.status, event->text);
                    }
                    if (event->code == QREV_CONNECTED) DestroyWindow(hwnd);
                }
            }
            free(event);
        }
        return 0;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        qr_stop();
        ZeroMemory(&p, sizeof(p));
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void pair_open(HWND owner)
{
    if (p.frame && IsWindow(p.frame)) {
        SetForegroundWindow(p.frame);
        return;
    }
    UINT dpi = wnd_dpi(owner);
    WNDCLASSW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.lpfnWndProc = pair_proc;
    wc.hInstance = g_hInst;
    wc.lpszClassName = L"scrdock_pair_cls";
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    RegisterClassW(&wc);

    int w96 = 440, h96 = 460;
    RECT or_;
    GetWindowRect(owner, &or_);
    int mx = or_.left + 40;
    int my = or_.top + 60;
    p.frame = CreateWindowExW(0, L"scrdock_pair_cls", L"scrdock 配对",
                              WS_POPUP,
                              mx, my,
                              MulDiv(w96, dpi, 96), MulDiv(h96, dpi, 96),
                              owner, NULL, g_hInst, NULL);
    if (!p.frame) {
        return;
    }
    mgr_dark_titlebar(p.frame);

    /* Tab strip cells */
    p.tabRc[0].left = MulDiv(16, dpi, 96);
    p.tabRc[0].top = MulDiv(48, dpi, 96);
    p.tabRc[0].right = MulDiv(136, dpi, 96);
    p.tabRc[0].bottom = MulDiv(80, dpi, 96);

    p.tabRc[1].left = MulDiv(146, dpi, 96);
    p.tabRc[1].top = MulDiv(48, dpi, 96);
    p.tabRc[1].right = MulDiv(266, dpi, 96);
    p.tabRc[1].bottom = MulDiv(80, dpi, 96);

    /* QR Box (Client coordinates) */
    p.qrBox.left = MulDiv(120, dpi, 96);
    p.qrBox.top = MulDiv(90, dpi, 96);
    p.qrBox.right = MulDiv(320, dpi, 96);
    p.qrBox.bottom = MulDiv(290, dpi, 96);

    HWND f = p.frame;

    /* 扫码配对控件 */
    p.qrStatus = mkctl(f, L"STATIC", SS_NOPREFIX | SS_CENTER,
                       L"", 16, 298, 408, 44, 0, dpi);
    p.qrRefresh = mkctl(f, L"BUTTON", WS_TABSTOP,
                        L"重新生成二维码", 145, 348, 150, MG_BTN_H_96, MID_PAIR_QR_REFRESH, dpi);
    p.qrTip = mkctl(f, L"STATIC", SS_NOPREFIX | SS_CENTER,
                    L"支持 Android 11 及以上。\n请使用无线调试扫码，勿用相机或微信。\n手机与电脑需在同一局域网。",
                    16, 390, 408, 60, 0, dpi);

    /* 手动配对控件 */
    p.lblAddr = mkctl(f, L"STATIC", SS_NOPREFIX | SS_CENTERIMAGE,
                      L"配对地址 (ip:端口)", 16, 100, 130, MG_ROW_H_96, 0, dpi);
    p.edAddr = mkctl(f, L"EDIT", ES_AUTOHSCROLL | WS_TABSTOP,
                     L"", 152, 100, 260, MG_ROW_H_96, MID_PAIR_ADDR, dpi);
    p.lblCode = mkctl(f, L"STATIC", SS_NOPREFIX | SS_CENTERIMAGE,
                      L"配对码", 16, 148, 130, MG_ROW_H_96, 0, dpi);
    p.edCode = mkctl(f, L"EDIT", ES_NUMBER | ES_AUTOHSCROLL | WS_TABSTOP,
                     L"", 152, 148, 120, MG_ROW_H_96, MID_PAIR_CODE, dpi);
    p.go = mkctl(f, L"BUTTON", WS_TABSTOP, L"开始配对",
                 152, 196, 110, MG_BTN_H_96, MID_PAIR_GO, dpi);
    p.out = mkctl(f, L"STATIC", SS_NOPREFIX | SS_CENTERIMAGE, L"",
                  16, 246, 408, 56, 0, dpi);
    p.manualTip = mkctl(f, L"STATIC", SS_NOPREFIX | SS_CENTERIMAGE,
                        L"手机: 设置 → 开发者选项 → 无线调试 → 用配对码配对设备",
                        16, 320, 408, MG_ROW_H_96, 0, dpi);

    pair_show_page(PAIR_PAGE_QR);
    ShowWindow(p.frame, SW_SHOW);
}


/* self-drawn tab strip, below the frameless header */
static void mgr_strip_layout(void)
{
    UINT dpi = wnd_dpi(m.frame);
    int i;
    RECT cli;
    GetClientRect(m.frame, &cli);
    m.hdrRc.left = 0;
    m.hdrRc.top = 0;
    m.hdrRc.right = cli.right;
    m.hdrRc.bottom = MulDiv(42, dpi, 96);
    m.closeRc.left = cli.right - MulDiv(46, dpi, 96);
    m.closeRc.top = MulDiv(7, dpi, 96);
    m.closeRc.right = cli.right - MulDiv(10, dpi, 96);
    m.closeRc.bottom = MulDiv(37, dpi, 96);
    for (i = 0; i < MPAGE_COUNT; i++) {
        int x = 12 + i * MulDiv(138, dpi, 96);
        m.tabRc[i].left = MulDiv(x, dpi, 96);
        m.tabRc[i].top = MulDiv(52, dpi, 96);
        m.tabRc[i].right = m.tabRc[i].left + MulDiv(130, dpi, 96);
        m.tabRc[i].bottom = m.tabRc[i].top + MulDiv(34, dpi, 96);
    }
}

static void mgr_header_paint(HDC dc)
{
    UINT dpi = wnd_dpi(m.frame);
    /* title text, light on dark */
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(235, 235, 235));
    HGDIOBJ old_f = SelectObject(dc, m.fontB ? m.fontB : g.fUi);
    RECT tr = m.hdrRc;
    tr.left += MulDiv(16, dpi, 96);
    tr.right -= MulDiv(56, dpi, 96);
    DrawTextW(dc, L"scrdock 管理", -1, &tr,
              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    /* close cell */
    RECT rc = m.closeRc;
    HBRUSH br = CreateSolidBrush(RGB(43, 43, 43));
    HPEN pen = CreatePen(PS_SOLID, 1, RGB(70, 70, 70));
    HGDIOBJ old_pen = SelectObject(dc, pen);
    HGDIOBJ old_br = SelectObject(dc, br);
    RoundRect(dc, rc.left, rc.top, rc.right, rc.bottom, 6, 6);
    SelectObject(dc, old_br);
    SelectObject(dc, old_pen);
    DeleteObject(pen);
    DeleteObject(br);
    SetTextColor(dc, RGB(240, 240, 240));
    if (g.glyphsOk) {
        SelectObject(dc, g.fGlyph);
        DrawTextW(dc, L"\uE8BB", -1, &rc,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    } else {
        DrawTextW(dc, L"X", -1, &rc,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    SelectObject(dc, old_f);
}

static void mgr_strip_paint(HDC dc)
{
    static const wchar_t *names[MPAGE_COUNT] = {
        L"设备", L"参数", L"路径"
    };
    int i;
    for (i = 0; i < MPAGE_COUNT; i++) {
        RECT rc = m.tabRc[i];
        bool active = (i == m.tabSel);
        HBRUSH br = CreateSolidBrush(active ? RGB(44, 96, 160)
                                            : RGB(43, 43, 43));
        HPEN pen = CreatePen(PS_SOLID, 1, active ? RGB(70, 120, 180)
                                                 : RGB(70, 70, 70));
        HGDIOBJ old_pen = SelectObject(dc, pen);
        HGDIOBJ old_br = SelectObject(dc, br);
        RoundRect(dc, rc.left, rc.top, rc.right, rc.bottom, 6, 6);
        SelectObject(dc, old_br);
        SelectObject(dc, old_pen);
        DeleteObject(pen);
        DeleteObject(br);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(240, 240, 240));
        HGDIOBJ old_f = SelectObject(dc, m.font ? m.font : g.fUi);
        DrawTextW(dc, names[i], -1, &rc,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(dc, old_f);
    }
}

static void mgr_switch_page(int idx)
{
    if (idx < 0 || idx >= MPAGE_COUNT || !m.frame) {
        return;
    }
    m.tabSel = idx;
    mgr_show_page(idx);
    InvalidateRect(m.frame, NULL, FALSE);
}

static LRESULT CALLBACK mgr_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            RECT rc;
            GetClientRect(hwnd, &rc);
            HBRUSH br = CreateSolidBrush(RGB(32, 32, 32));
            FillRect(dc, &rc, br);
            DeleteObject(br);
            mgr_header_paint(dc);
            mgr_strip_paint(dc);
            EndPaint(hwnd, &ps);
            return 0;
        }
    case WM_NCHITTEST:
        {
            /* frameless: the header acts as the caption (dragging), except
             * the close cell which stays a normal click target */
            POINT pt;
            pt.x = GET_X_LPARAM(lp);
            pt.y = GET_Y_LPARAM(lp);
            ScreenToClient(hwnd, &pt);
            if (PtInRect(&m.closeRc, pt)) {
                return HTCLIENT;
            }
            if (PtInRect(&m.hdrRc, pt)) {
                return HTCAPTION;
            }
        }
        break;
    case WM_LBUTTONDOWN:
        {
            POINT pt;
            pt.x = GET_X_LPARAM(lp);
            pt.y = GET_Y_LPARAM(lp);
            if (PtInRect(&m.closeRc, pt)) {
                DestroyWindow(hwnd);
                return 0;
            }
            int i;
            for (i = 0; i < MPAGE_COUNT; i++) {
                if (PtInRect(&m.tabRc[i], pt)) {
                    mgr_switch_page(i);
                    break;
                }
            }
        }
        return 0;
    case WM_NOTIFY:
        {
            NMHDR *nm = (NMHDR *) lp;
            if (nm->idFrom == MID_LV && nm->code == NM_DBLCLK) {
                mgr_connect_selected();
                return 0;
            }
        }
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case MID_REFRESH:
            meta_spawn();
            break;
        case MID_CONNECT:
            mgr_connect_selected();
            break;
        case MID_DISCONNECT:
            {
                wchar_t serial[64];
                if (ses_disconnect_selected(mgr_selected_serial(serial, 64)
                                             ? serial : NULL)) {
                    wcscpy(g.tipStatus, L"已断开会话");
                }
                mgr_refresh();
                InvalidateRect(g.hwnd, NULL, FALSE);
            }
            break;
        case MID_WIFI_DISCONNECT:
            {
                wchar_t serial[64];
                if (wifi_prepare_disconnect(mgr_selected_serial(serial, 64) ? serial : NULL)) {
                    if (wifi_spawn_cmd(3, serial, NULL)) {
                        swprintf(g.tipStatus, TIP_STATUS_LEN, L"正在断开无线连接: %s", serial);
                    } else {
                        wcscpy(g.tipStatus, L"启动断开任务失败，请重试");
                    }
                }
                if (m.status) SetWindowTextW(m.status, g.tipStatus);
            }
            break;
        case MID_CHK_WIRELESS:
            g.cfg.wireless = ISCHK(m.chkWireless);
            ini_save();
            wcscpy(g.tipStatus, g.cfg.wireless
                   ? L"无线已开启：下次连接经 USB 切到 WiFi (--tcpip)"
                   : L"无线已关闭");
            break;
        case MID_WIFI_GO:
            {
                wchar_t a[80];
                GetWindowTextW(m.wifiEd, a, 80);
                wchar_t *e = a + wcslen(a);
                while (e > a && e[-1] == L' ') {
                    *--e = L'\0';
                }
                if (a[0]) {
                    wchar_t addr[84], port[16];
                    GetWindowTextW(m.wifiPort, port, 16);
                    if (!wifi_build_address(a, port, addr, 84)) {
                        SetWindowTextW(m.status, L"请分别填写 IP 地址和端口（1–65535，默认 5555）");
                        break;
                    }
                    SetWindowTextW(m.wifiPort, wcsrchr(addr, L':') + 1);
                    SetWindowTextW(m.status, L"连接中…");
                    wifi_spawn_cmd(0, addr, NULL);
                } else {
                    /* empty box: discover paired devices over mDNS */
                    SetWindowTextW(m.status, L"正在发现无线设备…");
                    wifi_spawn_cmd(2, NULL, NULL);
                }
            }
            break;
        case MID_PAIR:
            if (m.frame) {
                pair_open(m.frame);
            }
            break;
        case MID_OPT_SAVE:
            mgr_opt_save();
            mgr_update_status();
            break;
        case MID_PATH_SAVE:
            mgr_path_save();
            mgr_refresh();
            break;
        case MID_DETECT:
            {
                uintptr_t th = _beginthreadex(NULL, 0, detect_thread,
                                              NULL, 0, NULL);
                if (th) {
                    CloseHandle((HANDLE) th);
                }
            }
            break;
        case MID_SCRCPY_BR:
            mgr_browse(m.scrcpyEd);
            break;
        case MID_ADB_BR:
            mgr_browse(m.adbEd);
            break;
        default:
            break;
        }
        return 0;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        if (m.brBg) {
            DeleteObject(m.brBg);
        }
        if (m.brEdit) {
            DeleteObject(m.brEdit);
        }
        if (m.font) {
            DeleteObject(m.font);
        }
        if (m.fontB) {
            DeleteObject(m.fontB);
        }
        ZeroMemory(&m, sizeof(m));
        /* A process handle is not a usable UI. Close the hidden owner when
         * no mirror remains, but defer until this owned window has finished
         * destruction: destroying the owner here re-enters window teardown. */
        if (g.hwnd && !g.closing && (!g.target || !IsWindow(g.target))) {
            PostMessageW(g.hwnd, WM_CLOSE, 0, 0);
        }
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void mgr_open(void)
{
    if (m.frame && IsWindow(m.frame)) {
        ShowWindow(m.frame, SW_RESTORE);
        SetForegroundWindow(m.frame);
        mgr_refresh();
        return;
    }

    UINT dpi = wnd_dpi(g.hwnd);
    m.tabSel = MPAGE_DEV;
    m.brBg = CreateSolidBrush(RGB(32, 32, 32));
    m.brEdit = CreateSolidBrush(RGB(43, 43, 43));
    m.font = mgr_font_make(false, dpi);   /* 10.5pt */
    m.fontB = mgr_font_make(true, dpi);

    WNDCLASSW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.lpfnWndProc = mgr_wndproc;
    wc.hInstance = g_hInst;
    wc.lpszClassName = L"scrdock_mgr_cls";
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hIcon = LoadIconW(g_hInst, MAKEINTRESOURCEW(1));
    RegisterClassW(&wc); /* already-registered is fine */

    WNDCLASSW wpCls;
    ZeroMemory(&wpCls, sizeof(wpCls));
    wpCls.lpfnWndProc = mgr_page_proc;
    wpCls.hInstance = g_hInst;
    wpCls.lpszClassName = L"scrdock_mgrpage_cls";
    RegisterClassW(&wpCls); /* no background brush: page paints itself */

    /* frameless floating window: self-drawn header (title + close), no
     * system caption — a dark native title bar keeps near-black caption
     * text on some Windows builds, so it is not used at all. Opened next
     * to the toolbar so it lands on the same monitor (same DPI). */
    DWORD style = WS_POPUP | WS_MINIMIZEBOX;
    int mx = CW_USEDEFAULT;
    int my = CW_USEDEFAULT;
    int mw = MulDiv(MGR_W_96, dpi, 96);
    int mh = MulDiv(MGR_H_96, dpi, 96);
    {
        RECT tr;
        if (g.hwnd && GetWindowRect(g.hwnd, &tr)) {
            HMONITOR mon = MonitorFromWindow(g.hwnd,
                                             MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi;
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(mon, &mi)) {
                mx = tr.right + MulDiv(16, dpi, 96);
                my = tr.top;
                if (mx + mw > mi.rcWork.right) {
                    mx = mi.rcWork.right - mw;
                }
                if (my + mh > mi.rcWork.bottom) {
                    my = mi.rcWork.bottom - mh;
                }
                if (mx < mi.rcWork.left) {
                    mx = mi.rcWork.left;
                }
                if (my < mi.rcWork.top) {
                    my = mi.rcWork.top;
                }
            }
        }
    }
    m.frame = CreateWindowExW(0, L"scrdock_mgr_cls", L"scrdock 管理", style,
                              mx, my, mw, mh,
                              g.hwnd, NULL, g_hInst, NULL);
    if (!m.frame) {
        return;
    }
    mgr_dark_titlebar(m.frame);
    mgr_strip_layout();

    int i;
    for (i = 0; i < MPAGE_COUNT; i++) {
        m.page[i] = CreateWindowExW(0, L"scrdock_mgrpage_cls", L"",
                                    WS_CHILD, 0, 0, 0, 0,
                                    m.frame, NULL, g_hInst, NULL);
    }
    mgr_create_dev_page(m.page[MPAGE_DEV], dpi);
    mgr_create_opt_page(m.page[MPAGE_OPT], dpi);
    mgr_create_path_page(m.page[MPAGE_PATH], dpi);

    /* pages fill the area below the header and tab strip */
    int px = MulDiv(12, dpi, 96);
    int py = MulDiv(94, dpi, 96);
    int pw = MulDiv(MGR_W_96 - 24, dpi, 96);
    int ph = MulDiv(MGR_H_96 - 106, dpi, 96);
    for (i = 0; i < MPAGE_COUNT; i++) {
        SetWindowPos(m.page[i], NULL, px, py, pw, ph,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }
    mgr_show_page(MPAGE_DEV);

    ShowWindow(m.frame, SW_SHOW);
    mgr_refresh();
}

static void mgr_toggle(void)
{
    if (m.frame && IsWindow(m.frame)) {
        DestroyWindow(m.frame);
    } else {
        mgr_open();
    }
}

/* ------------------------------------------------------------------ */
/* actions                                                             */

#ifndef MAPVK_VK_TO_VSC_EX
#define MAPVK_VK_TO_VSC_EX 4
#endif

/* Post one key message with a proper lParam (scancode + extended bit), so
 * SDL3 maps it exactly like a real keypress. */
static void post_key(HWND hwnd, bool down, WORD vk, bool alt_held)
{
    UINT vsc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX);
    LPARAM lp = 1; /* repeat count */
    if (vsc & 0xE000) {
        lp |= (LPARAM) 1 << 24; /* extended key (arrows etc.) */
    }
    lp |= (LPARAM)(vsc & 0xFF) << 16;
    if (alt_held) {
        lp |= (LPARAM) 1 << 29; /* context code for WM_SYSKEY* */
    }
    if (!down) {
        lp |= (LPARAM) 1 << 30; /* previous key state */
        lp |= (LPARAM) 1 << 31; /* transition state */
    }
    PostMessageW(hwnd, down ? WM_SYSKEYDOWN : WM_SYSKEYUP, vk, lp);
}

/* Instant control: post MOD(lalt)+key straight into the scrcpy window.
 * scrcpy processes key events without focus gating (app/src/input_manager.c
 * sc_input_manager_process_key) and injects over its own control socket in
 * about a frame — no adb spawn, no per-key "input" app_process startup
 * (the 300ms+ that made adb keyevent feel sluggish). */
static bool send_scrcpy_shortcut_ex(WORD vk, int presses)
{
    HWND t = g.target;
    if (!t || !IsWindow(t) || !vk) {
        return false;
    }
    post_key(t, true, VK_LMENU, false);
    int i;
    for (i = 0; i < presses; i++) {
        post_key(t, true, vk, true);
        post_key(t, false, vk, true);
    }
    post_key(t, false, VK_LMENU, true);
    return true;
}

static bool send_scrcpy_shortcut(WORD vk)
{
    /* Single press; scrcpy double-press shortcuts (e.g. MOD+n+n = expand
     * settings panel) use _ex(vk, 2) — input_manager.c tracks key_repeat. */
    return send_scrcpy_shortcut_ex(vk, 1);
}

/* auto: use shortcuts only when we launched scrcpy with our pinned MOD
 * (a foreign instance may use a different --shortcut-mod, in which case
 * the keys would be forwarded to the device as typed characters). */
static bool use_shortcut_controls(void)
{
    if (g.attached) return false;
    if (g.cfg.control == 1) {
        return true;
    }
    if (g.cfg.control == 2) {
        return false;
    }
    return g.launched && g.pinned_mod;
}

static void button_fire(int id)
{
    if (id == ID_CLOSE) {
        DestroyWindow(g.hwnd);
        return;
    }
    if (id == ID_PIN) {
        g.pinned = !g.pinned;
        apply_pin_state();
        InvalidateRect(g.hwnd, NULL, FALSE);
        return;
    }
    if (id == ID_MGR) {
        mgr_toggle();
        return;
    }
    if (g.attached) {
        wcscpy(g.tipStatus, L"附着会话的设备未确认，请在管理窗口选择设备并连接");
        mgr_open();
        return;
    }
    if (!g.adbOk && !use_shortcut_controls()) {
        return;
    }
    switch (id) {
    case ID_HOME:
    case ID_BACK:
    case ID_APPSW:
    case ID_POWER:
    case ID_VOLUP:
    case ID_VOLDN:
        if (use_shortcut_controls() && send_scrcpy_shortcut(kVk[id])) {
            break;
        }
        adb_spawn(L" shell input keyevent %d", kKeycode[id]);
        break;
    case ID_NOTIF:
        if (use_shortcut_controls() && send_scrcpy_shortcut(kVk[ID_NOTIF])) {
            break;
        }
        {
            struct AdbWork *w = adb_work_new();
            if (!w) break;
            uintptr_t th = _beginthreadex(NULL, 0, notif_thread,
                                          w, 0, NULL);
            if (th) {
                CloseHandle((HANDLE) th);
            } else free(w);
        }
        break;
    case ID_CC:
        /* adb-only: the MOD+n+n shortcut ALWAYS expands the notification
         * panel on the first press (scrcpy input_manager.c counts key
         * presses), which pops both panels on MIUI. cmd statusbar
         * expand-settings opens the control center alone. */
        {
            struct AdbWork *w = adb_work_new();
            if (!w) break;
            w->settings = true;
            uintptr_t th = _beginthreadex(NULL, 0, notif_thread,
                                          w, 0, NULL);
            if (th) {
                CloseHandle((HANDLE) th);
            } else free(w);
        }
        break;
    case ID_SHOT:
        {
            if (g.shotBusy) {
                break;
            }
            struct AdbWork *w = adb_work_new();
            if (!w) {
                break;
            }
            if (!make_shot_path(w->path, MAX_PATH)) {
                free(w);
                break;
            }
            g.shotBusy = true;
            uintptr_t th = _beginthreadex(NULL, 0, screenshot_thread, w,
                                          0, NULL);
            if (th) {
                CloseHandle((HANDLE) th);
            } else {
                g.shotBusy = false;
                free(w);
            }
        }
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------------ */
/* window procedure / loop                                             */

static void show_menu(HWND hwnd, int x, int y)
{
    HMENU menu = CreatePopupMenu();
    if (!menu) {
        return;
    }
    AppendMenuW(menu, MF_STRING, IDM_REDOCK, L"重新吸附 (&D)");
    AppendMenuW(menu, MF_STRING, IDM_EXIT, L"退出 (&X)");
    /* Tray-icon trick: popup menus dismiss correctly only for a foreground
     * window; briefly foreground, then release via the WM_NULL nudge. */
    SetForegroundWindow(hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, x, y, 0, hwnd, NULL);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

/* ------------------------------------------------------------------ */
/* device-list application + reconnect                                 */

static void reconn_arm(void)
{
    SetTimer(g.hwnd, TIMER_RECONN, 1500, NULL);
}

/* A selected device without a session is not a request to close another one. */
static bool ses_disconnect_selected(const wchar_t *serial)
{
    int idx = serial ? ses_find(serial) : g_active;
    if (serial && idx < 0) {
        wcscpy(g.tipStatus, L"所选设备没有投屏会话");
        return false;
    }
    if (idx < 0 || idx == g_active) {
        g.reconnPending = false;
        KillTimer(g.hwnd, TIMER_RECONN);
        close_scrcpy_and_wait();
        err_drain(true);
        if (g.hProc) {
            CloseHandle(g.hProc);
            g.hProc = NULL;
        }
        g.procGen = ++g_genSeq;
        g.pid = 0;
        g.target = NULL;
        hooks_remove();
        KillTimer(g.hwnd, TIMER_HUNT);
        int a = g_active;
        g_active = -1;
        if (a >= 0) {
            g_ses[a].hProc = NULL;
            g_ses[a].hErr = NULL;
            ses_free(a);
        }
        g.launched = false;
        g.attached = false;
        int next = ses_first_used();
        if (next >= 0) ses_become_active(next);
    } else {
        struct Session *s = &g_ses[idx];
        s->stopRequested = true;
        s->reconnPending = false;
        if (!s->hProc) {
            ses_free(idx); /* cancel an offline session's pending retry */
        } else if (s->target && IsWindow(s->target)) {
            PostMessageW(s->target, WM_CLOSE, 0, 0);
        } else {
            TerminateProcess(s->hProc, 1);
        }
    }
    return true;
}

static bool reconnect_device(wchar_t *serial, size_t cch)
{
    if (dev_online(serial)) return true;
    const wchar_t *wifi = wifi_serial_in_list(serial);
    if (wifi) {
        wcsncpy_s(serial, cch, wifi, _TRUNCATE);
        return dev_online(serial);
    }
    if (wcschr(serial, L':')) {
        adb_spawn(L" connect %s", serial);
    } else {
        const wchar_t *ip = wifi_ip_of(serial);
        if (ip) adb_spawn(L" connect %s:5555", ip);
    }
    return false;
}

static void ses_background_exit(int idx, DWORD code)
{
    if (g.closing || idx < 0 || idx >= SES_MAX || idx == g_active
            || !g_ses[idx].used) return;
    struct Session *s = &g_ses[idx];
    if (s->hErr) {
        CloseHandle(s->hErr);
        s->hErr = NULL;
    }
    s->target = NULL;
    state_session_finish_for_serial(s->serial, (int)code,
                                   (uint64_t)GetTickCount64());
    if (code == 2 && GetTickCount64() - s->launchTick > 10000) {
        s->reconnAttempts = 0;
    }
    if (code == 2 && !s->stopRequested && g.cfg.auto_reconnect
            && s->reconnAttempts < g.cfg.reconnect_attempts) {
        s->reconnPending = true;
        SetTimer(g.hwnd, TIMER_BG_RECONN, 1500, NULL);
        swprintf(g.tipStatus, TIP_STATUS_LEN, L"后台设备断开，等待重连: %s", s->serial);
    } else {
        swprintf(g.tipStatus, TIP_STATUS_LEN, L"会话已结束: %s", s->serial);
        ses_free(idx);
    }
    mgr_refresh();
}

static void ses_reconnect_background(void)
{
    bool pending = false;
    for (int i = 0; i < SES_MAX; i++) {
        struct Session *s = &g_ses[i];
        if (i == g_active || !s->used || !s->reconnPending || s->hProc) continue;
        if (s->stopRequested || !g.cfg.auto_reconnect
                || s->reconnAttempts >= g.cfg.reconnect_attempts) {
            s->reconnPending = false;
            continue;
        }
        s->reconnAttempts++;
        if (reconnect_device(s->serial, 64)) {
            /* Launch in the same slot without taking focus from the active device. */
            launch_scrcpy_ex(s->serial, false);
        }
        if (s->reconnPending) pending = true;
    }
    if (!pending) KillTimer(g.hwnd, TIMER_BG_RECONN);
    mgr_refresh();
}

/* Promote a background session to be the toolbar-controlled one: swap the
 * fields between g.* and the previous active slot, re-target the hooks and
 * start hunting for this session's SDL window. */
static void ses_become_active(int idx)
{
    struct Session *s;
    if (idx < 0 || idx >= SES_MAX || !g_ses[idx].used || idx == g_active) {
        return;
    }
    s = &g_ses[idx];
    if (!s->hProc && !s->reconnPending) {
        /* Keep the current session intact if a manual relaunch fails. */
        launch_scrcpy_ex(s->serial, true);
        return;
    }
    /* demote the current active session back into its slot */
    if (g_active >= 0 && g_active != idx) {
        struct Session *cur = &g_ses[g_active];
        cur->hProc = g.hProc;
        cur->hErr = g.hErr;
        cur->target = g.target;
        cur->pid = g.pid;
        cur->gen = g.procGen;
        cur->launchTick = g.launchTick;
        cur->reconnAttempts = g.reconnAttempts;
        cur->reconnPending = g.reconnPending;
        cur->pinned_mod = g.pinned_mod;
        wcsncpy(cur->serial, g.serial, 63);
        cur->serial[63] = L'\0';
        if (cur->reconnPending && !cur->hProc) {
            SetTimer(g.hwnd, TIMER_BG_RECONN, 1500, NULL);
        }
    }
    s = &g_ses[idx];
    g.hProc = s->hProc;
    g.hErr = s->hErr;
    g.pid = s->pid;
    g.procGen = s->gen;
    g.launchTick = s->launchTick;
    g.reconnAttempts = s->reconnAttempts;
    g.reconnPending = s->reconnPending;
    g.pinned_mod = s->pinned_mod;
    g.scrW = g.scrH = 0;
    g.errBuf[0] = '\0';
    g.errLine[0] = L'\0';
    wcsncpy(g.serial, s->serial, 127);
    g.serial[127] = L'\0';
    g.launched = true;
    g.attached = false;
    s->hProc = NULL;
    s->hErr = NULL;
    g_active = idx;
    g.target = NULL;
    KillTimer(g.hwnd, TIMER_RECONN);
    if (g.hProc) {
        hooks_install(g.pid);
        hunting_start();
    } else {
        hooks_remove();
        KillTimer(g.hwnd, TIMER_HUNT);
    }
    if (g.reconnPending && !g.hProc) {
        reconn_arm(); /* resume a pending reconnect of this session */
    }
    mgr_refresh();
    meta_spawn();
    InvalidateRect(g.hwnd, NULL, FALSE);
}

static void state_snapshot_apply(const struct DevList *dl)
{
    ScrdockStateDevice items[DEV_MAX];
    size_t count = 0;
    int i;

    if (!dl) {
        return;
    }
    ZeroMemory(items, sizeof(items));
    for (i = 0; i < dl->count && count < _countof(items); i++) {
        const struct DevInfo *src = &dl->v[i];
        ScrdockStateDevice *dst = &items[count];
        wchar_t ip[64];
        unsigned short port = 0;
        const wchar_t *usb_serial = NULL;
        ScrdockDeviceKind kind = SCRDOCK_DEVICE_USB;

        if (split_wifi_serial(src->serial, ip, _countof(ip), &port)) {
            kind = SCRDOCK_DEVICE_WIFI;
            usb_serial = wifi_serial_of_ip(ip);
        } else {
            ip[0] = L'\0';
            usb_serial = src->serial;
        }
        if (!scrdock_make_device_id(usb_serial ? SCRDOCK_DEVICE_USB : kind,
                                    usb_serial, ip, dst->device_id,
                                    _countof(dst->device_id))) {
            continue;
        }
        if (!scrdock_make_connection_id(kind, src->serial, ip, port,
                                        dst->connection_id,
                                        _countof(dst->connection_id))) {
            continue;
        }
        wcsncpy_s(dst->serial, _countof(dst->serial),
                  usb_serial ? usb_serial : src->serial, _TRUNCATE);
        wcsncpy_s(dst->ip, _countof(dst->ip), ip, _TRUNCATE);
        dst->port = port;
        wcsncpy_s(dst->state, _countof(dst->state), src->state, _TRUNCATE);
        dst->online = wcscmp(src->state, L"device") == 0;
        count++;
    }
    if (!scrdock_snapshot_replace(&g.state_snapshot, items, count,
                                  false, true, 0)) {
        dbg_log(L"state: unable to update device snapshot\n");
    }
}

static void state_snapshot_mark_stale(unsigned error_code)
{
    ScrdockStateDevice items[DEV_MAX];
    size_t count = g.state_snapshot.count;

    if (count > _countof(items)) {
        count = _countof(items);
    }
    if (count != 0) {
        memcpy(items, g.state_snapshot.items,
               count * sizeof(g.state_snapshot.items[0]));
    }
    if (!scrdock_snapshot_replace(&g.state_snapshot, items, count, true,
                                  g.state_snapshot.probed, error_code)) {
        dbg_log(L"state: unable to mark device snapshot stale\n");
    }
}

/* UI-thread application of a fresh device snapshot (takes ownership). */
static void devlist_apply(struct DevList *dl)
{
    if (!dl) {
        return;
    }
    struct DevList *old = g.devList;
    bool changed = !old || old->count != dl->count;
    if (!changed && dl->count <= DEV_MAX) {
        changed = memcmp(old->v, dl->v,
                         sizeof(struct DevInfo) * (size_t) dl->count) != 0;
    }
    g.devList = dl;
    free(old);
    state_snapshot_apply(dl);

    /* Active/reconnecting sessions keep their identity across disconnects.
     * Only an idle auto-mode toolbar selects the unique online device. */
    if (!g.attached && !g.cfg.serial[0] && g_active < 0 && !g.reconnPending
            && !g.launched && !dev_online(g.serial)) {
        int i;
        g.serial[0] = L'\0';
        for (i = 0; i < g.devList->count; i++) {
            if (dev_count_online() == 1
                    && wcscmp(g.devList->v[i].state, L"device") == 0) {
                wcsncpy(g.serial, g.devList->v[i].serial, 127);
                g.serial[127] = L'\0';
                break;
            }
        }
    }
    g.devNone = (dev_count_online() == 0);

    if (g.bootLaunch && g.serial[0] && dev_online(g.serial)) {
        /* first snapshot: the serial is resolved, so launch with -s */
        g.bootLaunch = false;
        if (!launch_scrcpy()) {
            swprintf(g.tipStatus, TIP_STATUS_LEN,
                     L"启动 scrcpy 失败 (code %lu)", GetLastError());
            mgr_open();
        }
    } else if (g.bootLaunch && !m.frame) {
        mgr_open(); /* zero or multiple devices: let the user select */
    }

    /* the device came back while we were waiting to reconnect */
    if (g.reconnPending && !g.hProc && dev_online(g.serial)) {
        reconn_arm();
    }
    if (changed || g.devMeta.count == 0) {
        meta_spawn();
    }
    mgr_refresh();
    InvalidateRect(g.hwnd, NULL, FALSE);
}

static void teardown(HWND hwnd)
{
    if (g.closing) {
        return;
    }
    g.closing = true;
    hooks_remove();
    KillTimer(hwnd, TIMER_HUNT);
    KillTimer(hwnd, TIMER_SYNC);
    KillTimer(hwnd, TIMER_FLASH);
    KillTimer(hwnd, TIMER_TIP);
    KillTimer(hwnd, TIMER_RECONN);
    KillTimer(hwnd, TIMER_BG_RECONN);
    if (g.hTrack) {
        track_stop(); /* a poller stuck inside adb is cut by process exit */
    }
    if (g.hErr) {
        CloseHandle(g.hErr);
        g.hErr = NULL;
    }
    if (g.fGlyph) {
        DeleteObject(g.fGlyph);
        g.fGlyph = NULL;
    }
    if (g.fUi) {
        DeleteObject(g.fUi);
        g.fUi = NULL;
    }
    if (g.cfg.close_on_exit) {
        close_scrcpy_and_wait();
    }
    {
        /* background sessions do not survive the toolbar either */
        int i;
        for (i = 0; i < SES_MAX; i++) {
            if (g.cfg.close_on_exit && g_ses[i].used && g_ses[i].hProc) {
                TerminateProcess(g_ses[i].hProc, 1);
            }
            ses_free(i);
        }
    }
    scrdock_snapshot_dispose(&g.state_snapshot);
    scrdock_session_table_dispose(&g.state_sessions);
    PostQuitMessage(0);
}

static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_APP_ACTIVATE:
        if (!g.closing) {
            mgr_open();
            if (m.frame) SetForegroundWindow(m.frame);
        }
        return 0;
    case WM_CREATE:
        g.hwnd = hwnd;
        ensure_fonts(wnd_dpi(hwnd));
        layout_compute();
        SetWindowPos(hwnd, NULL, 0, 0, g.w, g.h,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        tooltip_window_create();
        return 0;

    case WM_NCHITTEST:
        {
            /* lParam is in SCREEN coordinates here; convert to client. */
            POINT pt;
            pt.x = GET_X_LPARAM(lp);
            pt.y = GET_Y_LPARAM(lp);
            ScreenToClient(hwnd, &pt);
            /* Buttons stay HTCLIENT (clicks); the background is HTCAPTION so
             * Windows provides free dragging of the frameless toolbar. */
            if (g.shown && hit_test(pt) >= 0) {
                return HTCLIENT;
            }
            return HTCAPTION;
        }

    case WM_NCLBUTTONDBLCLK:
        g.manual = false;
        dock_reposition(true);
        return 0;

    case WM_LBUTTONDBLCLK:
        /* Over a button: the first click already fired; ignore. */
        return 0;

    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;

    case WM_MOUSEMOVE:
        if (!g.tracking) {
            /* Arm TME_LEAVE only when the REAL cursor is inside the window:
             * arming it while the cursor is elsewhere makes Windows deliver
             * an immediate WM_MOUSELEAVE, wiping the hover state (this also
             * covers synthetic/programmatic WM_MOUSEMOVE input). */
            POINT rp;
            GetCursorPos(&rp);
            ScreenToClient(hwnd, &rp);
            if (rp.x >= 0 && rp.y >= 0 && rp.x < g.w && rp.y < g.h) {
                TRACKMOUSEEVENT t;
                t.cbSize = sizeof(t);
                t.dwFlags = TME_LEAVE;
                t.hwndTrack = hwnd;
                t.dwHoverTime = HOVER_DEFAULT;
                TrackMouseEvent(&t);
                g.tracking = true;
            }
        }
        {
            POINT mpt;
            mpt.x = GET_X_LPARAM(lp);
            mpt.y = GET_Y_LPARAM(lp);
            ClientToScreen(hwnd, &mpt);
            g.mousePt = mpt;
            int h = hit_test_lparam(lp);
            if (h != g.hover) {
                g.hover = h;
                tip_hide();
                InvalidateRect(hwnd, NULL, FALSE);
                if (h >= 0) {
                    /* mimic normal tooltip dwell before showing */
                    KillTimer(hwnd, TIMER_TIP);
                    SetTimer(hwnd, TIMER_TIP, 350, NULL);
                }
            } else if (g.tipShownFor >= 0) {
                /* follow the cursor while visible */
                RECT rc;
                GetWindowRect(g.tips, &rc);
                tip_position(rc.right - rc.left, rc.bottom - rc.top);
            }
        }
        return 0;

    case WM_MOUSELEAVE:
        g.tracking = false;
        tip_hide();
        if (g.hover != -1) {
            g.hover = -1;
            InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;

    case WM_LBUTTONDOWN:
        g.pressed = hit_test_lparam(lp);
        if (g.pressed >= 0) {
            SetCapture(hwnd); /* transient, for press-cancel only */
            InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;

    case WM_LBUTTONUP:
        {
            int up = hit_test_lparam(lp);
            int down = g.pressed;
            if (GetCapture() == hwnd) {
                ReleaseCapture();
            }
            g.pressed = -1;
            if (up >= 0 && up == down) {
                button_fire(up);
            }
            InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;

    case WM_CAPTURECHANGED:
        g.pressed = -1;
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;

    case WM_CONTEXTMENU:
        show_menu(hwnd, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
        return 0;

    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDM_REDOCK:
            g.manual = false;
            dock_reposition(true);
            break;
        case IDM_EXIT:
            DestroyWindow(hwnd);
            break;
        default:
            break;
        }
        return 0;

    case WM_ENTERSIZEMOVE:
    case WM_EXITSIZEMOVE:
        /* Fires around the user's drag of the toolbar: after the drag the
         * toolbar is in manual mode until re-docked. */
        if (msg == WM_EXITSIZEMOVE) {
            g.manual = true;
        }
        return 0;

    case WM_PAINT:
        paint_ui(hwnd);
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_DPICHANGED:
        ensure_fonts(HIWORD(wp));
        layout_compute();
        {
            RECT *sug = (RECT *) lp;
            SetWindowPos(hwnd, NULL, sug->left, sug->top,
                         sug->right - sug->left, sug->bottom - sug->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;

    case WM_TIMER:
        switch (wp) {
        case TIMER_HUNT:
            {
                HWND t = find_scrcpy_window(g.pid);
                if (t) {
                    adopt_target(t);
                }
            }
            break;
        case TIMER_SYNC:
            ses_drain_background();
            if (g.target && !IsWindow(g.target)) {
                hunting_start();
            }
            if (g.hErr) {
                err_drain(false); /* keep the pipe from filling up */
            }
            if (!g.hProc && !g.launched) {
                /* attach mode without a handle: poll for process exit
                 * (a launched child is handled via WM_APP_PROCEXIT) */
                if (g.pid && !find_scrcpy_pid()) {
                    DestroyWindow(hwnd);
                    return 0;
                }
            }
            dock_reposition(false);
            break;
        case TIMER_FLASH:
            KillTimer(hwnd, TIMER_FLASH);
            g.flashBtn = -1;
            InvalidateRect(hwnd, NULL, FALSE);
            break;
        case TIMER_TIP:
            KillTimer(hwnd, TIMER_TIP);
            if (g.hover >= 0) {
                tip_show(g.hover);
            }
            break;
        case TIMER_RECONN:
            KillTimer(hwnd, TIMER_RECONN);
            if (!g.reconnPending || g.hProc) {
                break;
            }
            if (g.reconnAttempts >= g.cfg.reconnect_attempts) {
                g.reconnPending = false;
                wcscpy(g.tipStatus, L"重连次数已用完，请打开管理窗口手动连接");
                mgr_refresh();
                break;
            }
            g.reconnAttempts++;
            if (!reconnect_device(g.serial, 128)) {
                reconn_arm(); /* next tick publishes budget exhaustion */
                break;
            }
            if (launch_scrcpy()) {
                swprintf(g.tipStatus, TIP_STATUS_LEN, L"已重连 (%d/%d)",
                         g.reconnAttempts, g.cfg.reconnect_attempts);
            } else {
                swprintf(g.tipStatus, TIP_STATUS_LEN,
                         L"重连失败: 无法启动 scrcpy (code %lu)",
                         GetLastError());
                g.reconnPending = true;
                reconn_arm();
            }
            mgr_refresh();
            InvalidateRect(hwnd, NULL, FALSE);
            break;
        case TIMER_BG_RECONN:
            ses_reconnect_background();
            break;
        default:
            break;
        }
        return 0;

    case WM_APP_DEVLIST:
        devlist_apply((struct DevList *) wp);
        return 0;

    case WM_APP_DEVSTALE:
        state_snapshot_mark_stale((unsigned)wp);
        return 0;

    case WM_APP_DEVMETA:
        {
            struct DevMetaBatch *mb = (struct DevMetaBatch *) wp;
            if (mb) {
                if (wcscmp(mb->selected, g.serial) == 0
                        && mb->scrW > 0 && mb->scrH > 0) {
                    g.scrW = mb->scrW;
                    g.scrH = mb->scrH;
                }
                int i;
                for (i = 0; i < mb->count; i++) {
                    if (mb->v[i].ip[0]) {
                        wifi_map_set(mb->v[i].serial, mb->v[i].ip);
                    }
                }
                g.devMeta = *mb;
                free(mb);
            }
            g.metaBusy = false;
            if (g.metaPending) {
                g.metaPending = false;
                meta_spawn();
            }
            mgr_refresh();
        }
        return 0;

    case WM_APP_DETECTED:
        {
            wchar_t *txt = (wchar_t *) wp;
            if (txt) {
                if (m.detectOut && IsWindow(m.detectOut)) {
                    SetWindowTextW(m.detectOut, txt);
                }
                free(txt);
            }
        }
        return 0;

    case WM_APP_WIFIDONE:
        {
            struct WifiResult *r = (struct WifiResult *) wp;
            if (r) {
                if (r->addr[0] && m.wifiEd && IsWindow(m.wifiEd)) {
                    wifi_fill_address(r->addr);
                }
                if (r->pair && p.out && IsWindow(p.out)) {
                    SetWindowTextW(p.out, r->text);
                } else if (m.status && IsWindow(m.status)) {
                    SetWindowTextW(m.status, r->text);
                }
                wcsncpy(g.tipStatus, r->text, TIP_STATUS_LEN - 1);
                g.tipStatus[TIP_STATUS_LEN - 1] = L'\0';
                free(r);
            }
        }
        return 0;

    case WM_APP_PROCEXIT:
        {
            if (g.closing || (unsigned) lp != g.procGen) {
                return 0; /* stale message from a previous child */
            }
            DWORD code = (DWORD) wp;
            err_drain(true);
            state_session_finish_for_serial(g.serial, (int)code,
                                           (uint64_t)GetTickCount64());
            if (code != 0) {
                err_last_line(g.errLine, 256);
            }
            if (!g.launched) {
                /* attached (foreign) instance: follow it out, as before */
                DestroyWindow(hwnd);
                return 0;
            }
            g.target = NULL;
            /* scrcpy exit codes: 0 = closed, 1 = startup failure,
             * 2 = device disconnected while running */
            if (code == 2 && GetTickCount64() - g.launchTick > 10000) {
                g.reconnAttempts = 0; /* stable session: fresh budget */
            }
            if (code == 2 && g.cfg.auto_reconnect
                    && g.reconnAttempts < g.cfg.reconnect_attempts) {
                g.reconnPending = true;
                /* wireless: after a --tcpip switch or a dropped WiFi link
                 * the device lives under an "ip:port" serial instead */
                if (!dev_online(g.serial)) {
                    const wchar_t *wf = wifi_serial_in_list(g.serial);
                    if (wf) {
                        wcsncpy(g.serial, wf, 127);
                        g.serial[127] = L'\0';
                    } else {
                        const wchar_t *base = wcschr(g.serial, L':')
                            ? g.serial : wifi_ip_of(g.serial);
                        if (base) {
                            wchar_t addr[80];
                            if (wcschr(base, L':')) {
                                wcsncpy(addr, base, 79);
                                addr[79] = L'\0';
                            } else {
                                swprintf(addr, 80, L"%s:5555", base);
                            }
                            adb_spawn(L" connect %s", addr);
                        }
                    }
                }
                swprintf(g.tipStatus, TIP_STATUS_LEN, L"设备断开，重连中 (%d/%d)",
                         g.reconnAttempts + 1, g.cfg.reconnect_attempts);
                reconn_arm();
                mgr_refresh();
                InvalidateRect(hwnd, NULL, FALSE);
                return 0;
            }
            if (code == 0) {
                /* user closed the active scrcpy window: retire the session
                 * and follow another one, or exit with the last one */
                int a = g_active;
                g_active = -1;
                if (a >= 0) {
                    g_ses[a].hProc = NULL; /* closed by run_loop already */
                    g_ses[a].hErr = NULL;  /* drained above */
                    ses_free(a);
                }
                g.launched = false;
                {
                    int next = ses_first_used();
                    if (next >= 0) {
                        ses_become_active(next);
                        return 0;
                    }
                }
                DestroyWindow(hwnd);
                return 0;
            }
            /* failed (and not reconnecting): stay alive, surface the error */
            swprintf(g.tipStatus, TIP_STATUS_LEN, L"scrcpy 已退出 (code %lu)",
                     code);
            {
                int a = g_active;
                g_active = -1;
                if (a >= 0) {
                    g_ses[a].hProc = NULL;
                    g_ses[a].hErr = NULL;
                    ses_free(a);
                }
                g.launched = false;
                {
                    int next = ses_first_used();
                    if (next >= 0) {
                        ses_become_active(next);
                    }
                }
            }
            if (!g.everDocked) {
                mgr_open(); /* e.g. boot failure: the manager shows why */
            }
            mgr_refresh();
            InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;

    case WM_APP_SESEXIT:
        ses_background_exit((int) wp, (DWORD) lp);
        return 0;

    case WM_APP_SHOTDONE:
        {
            struct AdbWork *w = (struct AdbWork *) lp;
            if (wp && w) swprintf(g.tipStatus, TIP_STATUS_LEN, L"已保存: %s", w->path);
            free(w);
        }
        g.shotBusy = false;
        g.flashBtn = ID_SHOT;
        g.flashOk = (wp != 0);
        if (!g.flashOk) {
            wcscpy(g.tipStatus, L"截图失败");
        }
        KillTimer(hwnd, TIMER_FLASH);
        SetTimer(hwnd, TIMER_FLASH, 1200, NULL);
        InvalidateRect(hwnd, NULL, FALSE);
        if (g.tipShownFor == ID_SHOT && g.tips) {
            tip_show(ID_SHOT); /* refresh the visible tip with the result */
        }
        return 0;

    case WM_DESTROY:
        teardown(hwnd);
        return 0;

    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static int run_loop(void)
{
    for (;;) {
        /* wait on the ACTIVE child (g.hProc) plus every background session */
        HANDLE hs[1 + SES_MAX];
        int map[1 + SES_MAX];
        int n = 0, i;
        if (g.hProc) {
            hs[n] = g.hProc;
            map[n] = -1;
            n++;
        }
        for (i = 0; i < SES_MAX; i++) {
            if (g_ses[i].used && g_ses[i].hProc) {
                hs[n] = g_ses[i].hProc;
                map[n] = i;
                n++;
            }
        }
        DWORD r = MsgWaitForMultipleObjectsEx(n, hs, INFINITE, QS_ALLINPUT,
                                              MWMO_INPUTAVAILABLE);
        if (n && r >= WAIT_OBJECT_0 && r < (DWORD) (WAIT_OBJECT_0 + n)) {
            int idx = map[r - WAIT_OBJECT_0];
            DWORD code = 0;
            GetExitCodeProcess(hs[r - WAIT_OBJECT_0], &code);
            if (idx < 0) {
                /* active child: the UI thread decides stay/reconnect/exit;
                 * procGen tags the message against a relaunched child */
                if (g.hwnd) {
                    PostMessageW(g.hwnd, WM_APP_PROCEXIT, (WPARAM) code,
                                 (LPARAM) g.procGen);
                }
                CloseHandle(g.hProc);
                g.hProc = NULL;
            } else {
                struct Session *s = &g_ses[idx];
                CloseHandle(s->hProc);
                s->hProc = NULL;
                if (g.hwnd) {
                    SendMessageW(g.hwnd, WM_APP_SESEXIT, (WPARAM) idx,
                                 (LPARAM) code);
                }
            }
            continue;
        }
        if (r == WAIT_OBJECT_0 + (DWORD) n) {
            MSG msg;
            while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    return (int) msg.wParam;
                }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        } else {
            /* WAIT_FAILED, or an out-of-range value after the handle set
             * changed mid-dispatch: exit the loop rather than spin. */
            if (r != WAIT_FAILED) {
                dbg_log(L"run_loop: unexpected wait result %lu (n=%d)", r, n);
            }
            break;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* entry point                                                         */

static void register_and_create(void)
{
    WNDCLASSW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.lpfnWndProc = wndproc;
    wc.hInstance = g_hInst;
    wc.lpszClassName = L"scrdock_cls";
    wc.style = CS_DBLCLKS;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hIcon = LoadIconW(g_hInst, MAKEINTRESOURCEW(1)); /* from scrdock.rc */
    RegisterClassW(&wc);

    /* Created hidden; shown (SW_SHOWNOACTIVATE) once the scrcpy window is
     * adopted, so the toolbar materializes directly in its docked spot.
     * NOT WS_EX_TOPMOST: ownership of the scrcpy window (set in adopt_target)
     * keeps us above it without floating above unrelated windows. */
    g.hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                             L"scrdock_cls", L"scrdock", WS_POPUP,
                             100, 100, 52, 420,
                             NULL, NULL, g_hInst, NULL);
}

static void activate_instance_window(HWND hwnd)
{
    if (!hwnd) return;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid) AllowSetForegroundWindow(pid);
    PostMessageW(hwnd, WM_APP_ACTIVATE, 0, 0);
}

int WINAPI wWinMain(HINSTANCE h_inst, HINSTANCE h_prev, PWSTR cmd_line,
                    int n_show)
{
    (void) h_prev; (void) cmd_line; (void) n_show;
    g_hInst = h_inst;

    init_dpi();

    INITCOMMONCONTROLSEX icc;
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_LISTVIEW_CLASSES | ICC_TAB_CLASSES | ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&icc);

    HANDLE hMutex = CreateMutexW(NULL, TRUE, L"Local\\scrdock_single");
    if (!hMutex) {
        return 1;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        activate_instance_window(FindWindowW(L"scrdock_cls", NULL));
        CloseHandle(hMutex);
        return 0;
    }

    get_exe_dir(g.exeDir);
    scrdock_snapshot_init(&g.state_snapshot);
    scrdock_session_table_init(&g.state_sessions, 20);
    ini_load();
    wifi_map_load();

    SECURITY_ATTRIBUTES sa;
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = NULL;
    sa.bInheritHandle = TRUE;
    g.hNul = CreateFileW(L"NUL", GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                         OPEN_EXISTING, 0, NULL);

    g.hover = g.pressed = g.flashBtn = -1;
    g.tipShownFor = -1;

    bool have_scrcpy;
    if (g.cfg.scrcpy[0] && file_exists(g.cfg.scrcpy)) {
        wcsncpy(g.scrcpyPath, g.cfg.scrcpy, MAX_PATH - 1);
        g.scrcpyPath[MAX_PATH - 1] = L'\0';
        have_scrcpy = true;
    } else {
        have_scrcpy = find_tool(L"scrcpy.exe", NULL, g.scrcpyPath);
    }

    /* resolve adb BEFORE launching: the boot launch wants -s <serial>,
     * which is only known after the first track-devices snapshot */
    if (g.cfg.adb[0]) {
        wcsncpy(g.adbPath, g.cfg.adb, MAX_PATH - 1);
        g.adbPath[MAX_PATH - 1] = L'\0';
        g.adbOk = file_exists(g.adbPath);
    } else {
        wchar_t scrcpy_dir[MAX_PATH];
        scrcpy_dir[0] = L'\0';
        if (have_scrcpy) {
            dir_of(g.scrcpyPath, scrcpy_dir, MAX_PATH);
        }
        g.adbOk = find_tool(L"adb.exe", scrcpy_dir, g.adbPath);
    }
    if (g.cfg.serial[0]) {
        wcsncpy(g.serial, g.cfg.serial, 127);
        g.serial[127] = L'\0';
    }

    g.pid = find_scrcpy_pid();
    if (g.pid) {
        /* Attach to the running instance; keep it alive on toolbar close. */
        g.attached = true;
        g.serial[0] = L'\0'; /* saved preferences do not identify this PID */
        g.hProc = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE
                              | PROCESS_QUERY_LIMITED_INFORMATION,
                              FALSE, g.pid);
        g.launched = false;
    } else if (!have_scrcpy) {
            MessageBoxW(NULL,
                        L"未找到 scrcpy.exe：\n"
                        L"请把 scrdock.exe 放到 scrcpy 所在目录，\n"
                        L"或确保 scrcpy 在 PATH 中。",
                        L"scrdock", MB_ICONERROR);
            CloseHandle(hMutex);
            return 1;
    } else if (g.adbOk) {
        /* adb known: wait for the first device snapshot, then launch with
         * -s <serial> (see devlist_apply) */
        g.bootLaunch = true;
    } else if (!launch_scrcpy()) {
            MessageBoxW(NULL, L"启动 scrcpy 失败。", L"scrdock", MB_ICONERROR);
            CloseHandle(hMutex);
            return 1;
    }

    register_and_create();
    if (!g.hwnd) {
        CloseHandle(hMutex);
        return 1;
    }

    SetTimer(g.hwnd, TIMER_SYNC, 500, NULL);

    if (g.pid) {
        /* attach mode: hook and hunt the existing window (a launched child
         * installs its own hooks inside launch_scrcpy) */
        hooks_install(g.pid);
        HWND t = find_scrcpy_window(g.pid);
        if (t) {
            adopt_target(t);
        } else {
            hunting_start();
        }
    }

    if (g.adbOk) {
        track_start();
    }

    int rc = run_loop();

    if (IsWindow(g.hwnd)) {
        DestroyWindow(g.hwnd);
    }
    if (g.launched && !g.everDocked
            && GetTickCount64() - g.launchTick < 5000) {
        MessageBoxW(NULL,
                    L"scrcpy 启动后立即退出。\n"
                    L"请检查设备是否已连接（可先手动运行 scrcpy 查看报错）。",
                    L"scrdock", MB_ICONWARNING);
    }

    if (g.hProc) {
        CloseHandle(g.hProc);
        g.hProc = NULL;
    }
    if (g.hNul && g.hNul != INVALID_HANDLE_VALUE) {
        CloseHandle(g.hNul);
        g.hNul = NULL;
    }
    CloseHandle(hMutex);
    return rc;
}
