/* Exercise the production state machine; substitute OS process/UI boundaries. */
#define WIN32_LEAN_AND_MEAN
#define UNICODE
#define _UNICODE
#include <windows.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

static bool timers[16], fail_launch;
static int launches, posted;
static wchar_t last_command[2048];
static DWORD process_exit_code;
static const char *capture_output;
static HANDLE inherited_output;
static int rotation_window_checks;
static int launches_before_first_frame;
static const HWND rotation_window = (HWND)(INT_PTR)1;
static DWORD rotation_window_pid;

static BOOL WINAPI fake_exit_code(HANDLE process, LPDWORD code)
{ (void) process; *code = process_exit_code; return TRUE; }

static UINT_PTR WINAPI fake_set_timer(HWND h, UINT_PTR id, UINT ms, TIMERPROC cb)
{
    (void) h; (void) ms; (void) cb;
    if (id < 16) timers[id] = true;
    return id;
}
static BOOL WINAPI fake_kill_timer(HWND h, UINT_PTR id)
{
    (void) h;
    if (id < 16) timers[id] = false;
    return TRUE;
}
static BOOL WINAPI fake_create_process(LPCWSTR app, LPWSTR cmd,
    LPSECURITY_ATTRIBUTES pa, LPSECURITY_ATTRIBUTES ta, BOOL inherit,
    DWORD flags, LPVOID env, LPCWSTR dir, LPSTARTUPINFOW si,
    LPPROCESS_INFORMATION pi)
{
    (void) app; (void) pa; (void) ta; (void) inherit;
    (void) flags; (void) env; (void) dir; (void) si;
    launches++;
    wcscpy_s(last_command, 2048, cmd);
    if (fail_launch) { SetLastError(ERROR_FILE_NOT_FOUND); return FALSE; }
    if (capture_output) {
        DWORD written;
        if (!WriteFile(si->hStdOutput, capture_output, (DWORD) strlen(capture_output), &written, NULL)) return FALSE;
        /* Keep a second writer handle alive like an unrelated concurrent child. */
        if (inherited_output) CloseHandle(inherited_output);
        if (!DuplicateHandle(GetCurrentProcess(), si->hStdOutput, GetCurrentProcess(),
                             &inherited_output, 0, FALSE, DUPLICATE_SAME_ACCESS)) return FALSE;
    }
    pi->hProcess = CreateEventW(NULL, TRUE, TRUE, NULL);
    pi->hThread = CreateEventW(NULL, TRUE, TRUE, NULL);
    pi->dwProcessId = 1234;
    return pi->hProcess && pi->hThread;
}
static BOOL WINAPI fake_post(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    (void) h; (void) msg; (void) wp; (void) lp;
    posted++;
    return TRUE;
}
static BOOL WINAPI fake_invalidate(HWND h, const RECT *r, BOOL erase)
{ (void) h; (void) r; (void) erase; return TRUE; }
static BOOL WINAPI fake_is_window(HWND h) { return h != NULL; }
static BOOL WINAPI fake_show(HWND h, int cmd) { (void) h; (void) cmd; return TRUE; }
static BOOL WINAPI fake_foreground(HWND h) { (void) h; return TRUE; }
static BOOL WINAPI fake_enum_windows(WNDENUMPROC callback, LPARAM data)
{
    return !rotation_window_pid || callback(rotation_window, data);
}
static DWORD WINAPI fake_window_pid(HWND h, LPDWORD pid)
{
    if (h != rotation_window || !rotation_window_pid) return GetWindowThreadProcessId(h, pid);
    if (pid) *pid = rotation_window_pid;
    return 1;
}
static int WINAPI fake_class_name(HWND h, LPWSTR cls, int size)
{
    if (h != rotation_window || !rotation_window_pid) return GetClassNameW(h, cls, size);
    wcscpy_s(cls, (size_t)size, L"SDL_app");
    return 7;
}
static BOOL WINAPI fake_window_visible(HWND h)
{
    if (h != rotation_window || !rotation_window_pid) return IsWindowVisible(h);
    if (++rotation_window_checks == 1) {
        launches_before_first_frame = launches;
        return FALSE;
    }
    return TRUE;
}
static HWINEVENTHOOK WINAPI fake_hook(DWORD first, DWORD last, HMODULE module,
    WINEVENTPROC cb, DWORD pid, DWORD tid, DWORD flags)
{
    (void) first; (void) last; (void) module; (void) cb;
    (void) pid; (void) tid; (void) flags;
    return NULL;
}

#define SetTimer fake_set_timer
#define KillTimer fake_kill_timer
#define CreateProcessW fake_create_process
#define GetExitCodeProcess fake_exit_code
#define PostMessageW fake_post
#define InvalidateRect fake_invalidate
#define IsWindow fake_is_window
#define EnumWindows fake_enum_windows
#define GetWindowThreadProcessId fake_window_pid
#define GetClassNameW fake_class_name
#define IsWindowVisible fake_window_visible
#define ShowWindow fake_show
#define SetForegroundWindow fake_foreground
#define SetWinEventHook fake_hook
#include "../scrdock.c"

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr); exit(1); \
} } while (0)

static void reset_state(void)
{
    if (inherited_output) CloseHandle(inherited_output);
    inherited_output = NULL;
    capture_output = NULL;
    rotation_window_pid = 0;
    rotation_window_checks = launches_before_first_frame = 0;
    if (g.hProc) CloseHandle(g.hProc);
    if (g.hErr) CloseHandle(g.hErr);
    free(g.devList);
    for (int i = 0; i < SES_MAX; i++) ses_free(i);
    ZeroMemory(&g, sizeof(g));
    ZeroMemory(&m, sizeof(m));
    ZeroMemory(g_wifiMap, sizeof(g_wifiMap));
    ZeroMemory(timers, sizeof(timers));
    g_active = -1;
    g.cfg.auto_reconnect = TRUE;
    g.cfg.reconnect_attempts = 2;
    wcscpy_s(g.scrcpyPath, MAX_PATH, L"scrcpy.exe");
    fail_launch = false;
    launches = posted = 0;
    process_exit_code = 0;
    last_command[0] = L'\0';
}

static void session(int idx, const wchar_t *serial, bool active)
{
    struct Session *s = &g_ses[idx];
    s->used = true;
    s->pid = (DWORD) (100 + idx);
    s->launchTick = GetTickCount64();
    wcscpy_s(s->serial, 64, serial);
    if (active) {
        g_active = idx;
        g.launched = true;
        g.pid = s->pid;
        g.hProc = CreateEventW(NULL, TRUE, TRUE, NULL);
        wcscpy_s(g.serial, 128, serial);
    }
}

static void online(const wchar_t *serial)
{
    if (!g.devList) g.devList = calloc(1, sizeof(*g.devList));
    CHECK(g.devList != NULL);
    g.devList->count = 1;
    wcscpy_s(g.devList->v[0].serial, 64, serial);
    wcscpy_s(g.devList->v[0].state, 16, L"device");
}

static void exit_background(int idx, DWORD code)
{
    if (g_ses[idx].hProc) CloseHandle(g_ses[idx].hProc);
    g_ses[idx].hProc = NULL;
    wndproc(NULL, WM_APP_SESEXIT, (WPARAM) idx, (LPARAM) code);
}

static void test_attachment(void)
{
    reset_state();
    g.attached = true;
    g.adbOk = true;
    g.cfg.control = 1; /* even a forced shortcut preference is unverified */
    wcscpy_s(g.serial, 128, L"A");
    CHECK(!use_shortcut_controls());
    CHECK(adb_work_new() == NULL);
    m.frame = (HWND) (INT_PTR) 1;
    for (int id = ID_HOME; id <= ID_VOLDN; id++) button_fire(id);
    CHECK(launches == 0 && posted == 0);
    CHECK(wcsstr(g.tipStatus, L"设备未确认") != NULL);
    m.frame = NULL;
    g.adbOk = false;
    g.serial[0] = L'\0';
    struct DevList *dl = calloc(1, sizeof(*dl));
    CHECK(dl != NULL);
    dl->count = 1;
    wcscpy_s(dl->v[0].serial, 64, L"A");
    wcscpy_s(dl->v[0].state, 16, L"device");
    devlist_apply(dl);
    CHECK(g.serial[0] == L'\0');
    CHECK(launch_scrcpy_ex(L"B", true));
    CHECK(!g.attached && wcscmp(g.serial, L"B") == 0);
    CHECK(use_shortcut_controls());
    puts("PASS attachment: block unverified controls, require explicit device launch");
}

static void test_disconnect(void)
{
    reset_state();
    session(0, L"A", true);
    HANDLE original = g.hProc;
    CHECK(!ses_disconnect_selected(L"B"));
    CHECK(g.hProc == original && g_active == 0 && g_ses[0].used);
    CHECK(WaitForSingleObject(original, 0) == WAIT_OBJECT_0);
    CHECK(ses_disconnect_selected(NULL));
    CHECK(!g.hProc && g_active == -1 && !g_ses[0].used);

    session(0, L"A", true);
    session(1, L"B", false);
    g_ses[1].reconnPending = true;
    CHECK(ses_disconnect_selected(L"B"));
    CHECK(g_active == 0 && g.hProc && !g_ses[1].used);
    session(1, L"B", false);
    g_ses[1].hProc = CreateEventW(NULL, TRUE, TRUE, NULL);
    g_ses[1].target = (HWND) (INT_PTR) 1;
    CHECK(ses_disconnect_selected(L"B"));
    CHECK(g_ses[1].stopRequested && posted == 1);
    exit_background(1, 2);
    CHECK(!g_ses[1].used && g_active == 0);
    puts("PASS disconnect: unknown selection preserves active session; explicit stop cancels retries");
}

static void test_background_reconnect(void)
{
    reset_state();
    session(0, L"A", true);
    session(1, L"B", false);
    HANDLE active = g.hProc;
    exit_background(1, 2);
    CHECK(g_ses[1].used && g_ses[1].reconnPending && timers[TIMER_BG_RECONN]);
    online(L"B");
    for (int attempt = 1; attempt <= 2; attempt++) {
        wndproc(NULL, WM_TIMER, TIMER_BG_RECONN, 0);
        CHECK(g_ses[1].hProc && !g_ses[1].reconnPending);
        CHECK(g_ses[1].reconnAttempts == attempt);
        CHECK(g_active == 0 && g.hProc == active && wcscmp(g.serial, L"A") == 0);
        CHECK(wcsstr(last_command, L" -s B") != NULL);
        exit_background(1, 2);
    }
    CHECK(!g_ses[1].used && launches == 2);
    ses_reconnect_background();
    CHECK(!timers[TIMER_BG_RECONN]);
    puts("PASS background reconnect: exit code reaches handler, bounded retries preserve active device");
}

static void test_exit_policy(void)
{
    for (DWORD code = 0; code <= 1; code++) {
        reset_state();
        session(1, L"B", false);
        exit_background(1, code);
        CHECK(!g_ses[1].used && !timers[TIMER_BG_RECONN]);
    }
    reset_state();
    session(1, L"B", false);
    g.cfg.auto_reconnect = FALSE;
    exit_background(1, 2);
    CHECK(!g_ses[1].used);
    reset_state();
    session(1, L"B", false);
    g_ses[1].launchTick = GetTickCount64() - 11000;
    g_ses[1].reconnAttempts = 2;
    exit_background(1, 2);
    CHECK(g_ses[1].reconnPending && g_ses[1].reconnAttempts == 0);
    puts("PASS exit policy: normal close, startup failure, disabled retries and stable-session budget");
}

static void test_failed_retries(void)
{
    for (int online_device = 0; online_device < 2; online_device++) {
        reset_state();
        session(0, L"A", true);
        session(1, L"B", false);
        exit_background(1, 2);
        fail_launch = true;
        if (online_device) online(L"B");
        for (int i = 0; i < 3; i++) ses_reconnect_background();
        CHECK(g_ses[1].used && !g_ses[1].hProc && !g_ses[1].reconnPending);
        CHECK(g_ses[1].reconnAttempts == 2 && !timers[TIMER_BG_RECONN]);
        CHECK(launches == (online_device ? 2 : 0));
        CHECK(g_active == 0 && g.hProc);
    }
    puts("PASS failed retries: offline devices and process creation failures stop at configured limit");
}

static void test_switch_pending(void)
{
    reset_state();
    session(0, L"A", true);
    CloseHandle(g.hProc);
    g.hProc = NULL;
    g.reconnPending = true;
    g.reconnAttempts = 1;
    session(1, L"B", false);
    g_ses[1].hProc = CreateEventW(NULL, TRUE, TRUE, NULL);
    ses_become_active(1);
    CHECK(g_active == 1 && g_ses[0].reconnPending && timers[TIMER_BG_RECONN]);
    ses_become_active(0);
    CHECK(g_active == 0 && !g.hProc && g.reconnPending && g.reconnAttempts == 1);
    CHECK(timers[TIMER_RECONN] && launches == 0);
    online(L"A");
    wndproc(NULL, WM_TIMER, TIMER_RECONN, 0);
    CHECK(g.hProc && !g.reconnPending && g.reconnAttempts == 2);
    CHECK(g_ses[1].hProc && launches == 1);
    puts("PASS session switch: pending retry and remaining budget survive promotion/demotion");
}

static void test_wifi_reconnect(void)
{
    reset_state();
    session(0, L"A", true);
    session(1, L"USB-B", false);
    wcscpy_s(g_wifiMap[0].serial, 64, L"USB-B");
    wcscpy_s(g_wifiMap[0].ip, 24, L"192.0.2.10");
    online(L"192.0.2.10:5555");
    exit_background(1, 2);
    ses_reconnect_background();
    CHECK(g_ses[1].hProc && g_ses[1].reconnAttempts == 1);
    CHECK(wcscmp(g_ses[1].serial, L"192.0.2.10:5555") == 0);
    CHECK(wcsstr(last_command, L" -s 192.0.2.10:5555") != NULL);
    CHECK(g_active == 0 && wcscmp(g.serial, L"A") == 0);
    puts("PASS wireless reconnect: remap serial in the existing background slot");
}

static void test_launch_preserves_sessions(void)
{
    reset_state();
    session(0, L"A", true);
    session(1, L"B", false);
    HANDLE active = g.hProc;
    fail_launch = true;
    ses_become_active(1);
    CHECK(g_active == 0 && g.hProc == active && g_ses[0].hProc == NULL);
    CHECK(wcscmp(g.serial, L"A") == 0 && g_ses[1].used && launches == 1);

    fail_launch = false;
    CloseHandle(g.hProc);
    g.hProc = NULL;
    g.reconnPending = true;
    g.reconnAttempts = 1;
    CHECK(launch_scrcpy_ex(L"B", true));
    CHECK(g_active == 1 && g.hProc && !g.reconnPending && g.reconnAttempts == 0);
    CHECK(g_ses[0].reconnPending && g_ses[0].reconnAttempts == 1);
    CHECK(timers[TIMER_BG_RECONN]);
    puts("PASS launch transitions: failure preserves active handles; new session retains old pending retry");
}

static void test_wireless_disconnect(void)
{
    reset_state();
    session(0, L"USB-A", true);
    HANDLE active = g.hProc;
    g.adbOk = true;
    CHECK(!wifi_prepare_disconnect(NULL));
    CHECK(!wifi_prepare_disconnect(L"USB-A"));
    CHECK(g.hProc == active && g_active == 0);
    session(1, L"192.0.2.10:5555", false);
    g_ses[1].reconnPending = true;
    CHECK(wifi_prepare_disconnect(L"192.0.2.10:5555"));
    CHECK(!g_ses[1].used && g.hProc == active && g_active == 0);
    CHECK(wifi_prepare_disconnect(L"adb-test._adb-tls-connect._tcp"));
    g.adbOk = false;
    CHECK(!wifi_prepare_disconnect(L"192.0.2.10:5555"));

    struct WifiWork w = {0};
    struct WifiResult r = {0};
    wcscpy_s(w.adb, MAX_PATH, L"C:\\ADB Tools\\adb.exe");
    wcscpy_s(w.a, 80, L"192.0.2.10:5555");
    wifi_disconnect_run(&w, &r);
    CHECK(wcscmp(last_command, L"\"C:\\ADB Tools\\adb.exe\" disconnect \"192.0.2.10:5555\"") == 0);
    CHECK(wcsstr(r.text, L"已断开无线连接") != NULL);
    CHECK(g.hProc == active && g_active == 0);
    process_exit_code = 1;
    wifi_disconnect_run(&w, &r);
    CHECK(wcsstr(r.text, L"断开无线失败") != NULL);
    fail_launch = true;
    wifi_disconnect_run(&w, &r);
    CHECK(wcsstr(r.text, L"断开无线失败") != NULL);
    puts("PASS wireless disconnect: selected endpoint only, cancel retries, reject USB, report failures");
}

static void test_wireless_address(void)
{
    wchar_t address[100];
    CHECK(wifi_build_address(L"192.0.2.10", L"5555", address, 100));
    CHECK(wcscmp(address, L"192.0.2.10:5555") == 0);
    CHECK(wifi_build_address(L" 192.0.2.10 ", L"", address, 100));
    CHECK(wcscmp(address, L"192.0.2.10:5555") == 0);
    CHECK(wifi_build_address(L"192.0.2.10", L"6000", address, 100));
    CHECK(wcscmp(address, L"192.0.2.10:6000") == 0);
    CHECK(wifi_build_address(L"2001:db8::1", L"65535", address, 100));
    CHECK(wcscmp(address, L"[2001:db8::1]:65535") == 0);
    CHECK(wifi_build_address(L"[2001:db8::1]", L"1", address, 100));
    CHECK(!wifi_build_address(L"192.0.2.10", L"0", address, 100));
    CHECK(!wifi_build_address(L"192.0.2.10", L"65536", address, 100));
    CHECK(!wifi_build_address(L"192.0.2.10", L"55x", address, 100));
    CHECK(!wifi_build_address(L"192.0.2.10:5555", L"5555", address, 100));
    CHECK(!wifi_build_address(L"192.0.2.10 --bad", L"5555", address, 100));
    puts("PASS wireless address: default/custom ports, IPv6 and invalid input");
}

static void test_device_capture(void)
{
    reset_state();
    capture_output = "List of devices attached\r\nUSB-A\tdevice\r\n192.0.2.10:5555\toffline\r\n\r\n";
    char output[512];
    DWORD code = 1;
    CHECK(capture_sync(L"fake-adb devices", output, sizeof(output), 1000, &code));
    CHECK(code == 0 && strcmp(output, capture_output) == 0);
    CHECK(inherited_output && WaitForSingleObject(inherited_output, 0) != WAIT_FAILED);
    struct DevList dl = {0};
    CHECK(devlist_parse(output, &dl) && dl.count == 2);
    CHECK(!devlist_parse("", &dl) && dl.count == 2);
    CHECK(!devlist_parse("error: daemon unavailable\n", &dl) && dl.count == 2);
    CHECK(!devlist_parse("List of devices attached\nUSB-A\tdev", &dl) && dl.count == 2);
    CHECK(!devlist_parse("List of devices attached", &dl) && dl.count == 2);
    CHECK(devlist_parse("* daemon started successfully *\nList of devices attached\nUSB-A\tdevice\n", &dl));
    CHECK(dl.count == 1);
    CHECK(devlist_parse("List of devices attached\r\n\r\n", &dl) && dl.count == 0);
    puts("PASS device capture: inherited writer, valid empty snapshots, reject failed/truncated captures");
}

static void test_connection_classification(void)
{
    CHECK(wcscmp(dev_conn_text(L"usb-serial"), L"USB") == 0);
    CHECK(wcscmp(dev_conn_text(L"192.0.2.10:5555"), L"网络") == 0);
    CHECK(wcscmp(dev_conn_text(L"emulator-5554"), L"模拟器") == 0);
    CHECK(wcscmp(dev_conn_text(L"adb-test._adb-tls-connect._tcp"), L"网络") == 0);
    CHECK(wcscmp(dev_conn_text(L"adb-test (2)._adb-tls-connect._tcp"), L"网络") == 0);
    puts("CLASSIFICATION USB=USB TCP=NETWORK MDNS=NETWORK MDNS2=NETWORK EMULATOR=EMULATOR");
}

static void test_rotation_guard(void)
{
    reset_state();
    struct RotationGuard guard;
    CHECK(!rotation_snapshot(&guard, L"USB-A"));
    CHECK(launches == 0);
    g.adbOk = true;
    wcscpy_s(g.adbPath, MAX_PATH, L"fake-adb.exe");
    capture_output = "\r\n0\r\n0\r\n1\r\n"; /* no HyperOS property */
    CHECK(!rotation_snapshot(&guard, L"USB-A"));
    capture_output = "OS2.0\r\n0\r\n1\r\n1\r\n"; /* already auto-rotating */
    CHECK(!rotation_snapshot(&guard, L"USB-A"));
    capture_output = "OS2.0\r\n0\r\nnull\r\n1\r\n"; /* setting unavailable */
    CHECK(!rotation_snapshot(&guard, L"USB-A"));
    capture_output = "OS2.0\r\n10\r\n0\r\n1\r\n";
    process_exit_code = 1;
    CHECK(!rotation_snapshot(&guard, L"USB-A"));
    process_exit_code = 0;
    CHECK(rotation_snapshot(&guard, L"USB-A"));
    CHECK(guard.user == 10 && guard.angle == 1);
    CHECK(wcsstr(last_command, L"-s \"USB-A\"") != NULL);
    CHECK(wcsstr(last_command, L"put system") == NULL);

    wcscpy_s(g.serial, _countof(g.serial), L"USB-B"); /* toolbar switched */
    capture_output = ""; /* HyperOS left the lock alone */
    CHECK(!rotation_restore(&guard));
    capture_output = "restored\r\n"; /* HyperOS flipped auto-rotate on */
    CHECK(rotation_restore(&guard));
    CHECK(wcsstr(last_command, L"-s \"USB-A\"") != NULL);
    CHECK(wcsstr(last_command, L"u=10; [ x$(am get-current-user) = x$u ]") != NULL);
    const wchar_t *read = wcsstr(last_command, L"get system accelerometer_rotation) = x1");
    const wchar_t *angle = wcsstr(last_command, L"put system user_rotation 1");
    const wchar_t *lock = wcsstr(last_command, L"put system accelerometer_rotation 0");
    CHECK(read && angle && lock && read < angle && angle < lock);

    guard.process = CreateEventW(NULL, TRUE, TRUE, NULL);
    CHECK(guard.process != NULL);
    int before = launches;
    CHECK(!rotation_restore(&guard));
    CHECK(launches == before);
    CloseHandle(guard.process);

    struct RotationGuard *worker = malloc(sizeof(*worker));
    CHECK(worker != NULL);
    *worker = guard;
    worker->process = CreateEventW(NULL, TRUE, FALSE, NULL);
    CHECK(worker->process != NULL);
    worker->pid = rotation_window_pid = 1234;
    rotation_thread(worker);
    CHECK(rotation_window_checks == 2 && launches_before_first_frame == before);
    CHECK(launches == before + 1);
    puts("PASS HyperOS rotation: locked snapshot, restore on settings flip, fixed device/user and exit cancellation");
}

int main(void)
{
    test_attachment();
    test_disconnect();
    test_background_reconnect();
    test_exit_policy();
    test_failed_retries();
    test_switch_pending();
    test_wifi_reconnect();
    test_launch_preserves_sessions();
    test_wireless_disconnect();
    test_wireless_address();
    test_device_capture();
    test_connection_classification();
    test_rotation_guard();
    reset_state();
    puts("PASS all session regression tests");
    return 0;
}
