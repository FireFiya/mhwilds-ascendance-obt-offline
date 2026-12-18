/*
 * Start_Offline.exe
 *
 * Launcher for the Monster Hunter Wilds: Ascendance OBT offline package.
 * Starts the game the same way as the original Play_Offline.exe and adds a few checks:
 *
 *   1. Checks that the package files are in place.
 *   2. If MonsterHunterWilds.exe is already running (left over from an earlier
 *      launch), asks whether to force-close it before starting. Default: No.
 *   3. Notes the save folder(s) and their newest file time, and copies them to
 *      mhws_offline\save_backups\<date_time>\ before the game starts
 *      (keeps the newest BackupKeep copies, default 10; 0 turns it off).
 *   4. Starts mhws_offline\inject_launcher.exe exactly like the original Play_Offline.exe
 *      and waits up to 120 seconds for it to finish.
 *   5. Confirms the game process started and its window appeared.
 *   6. Waits for the game to exit (process handle wait, no polling for exit).
 *      Staying alive until then keeps the Steam session, so Steam Input works
 *      when this exe is added to Steam as a non-Steam game.
 *   7. If the game window has been closed for LingerSeconds (default 30) but
 *      the process is still running, asks whether to force-close it (default:
 *      No). It never closes the game without that answer.
 *   8. If the game ends with a crash code, shows the code.
 *   9. Checks whether the save files were updated during this session.
 *
 * Everything is written to mhws_offline\launcher.log (UTF-8).
 * Settings: mhws_offline\launcher.ini
 *   [launcher]
 *   LingerSeconds=30
 *   BackupKeep=10
 *
 * Built by build_inject.cmd (MSVC):
 *   cl /O2 /utf-8 start_offline.c /Fe:Start_Offline.exe /link /SUBSYSTEM:WINDOWS advapi32.lib user32.lib
 */

#define _CRT_SECURE_NO_WARNINGS

#define WIN32_LEAN_AND_MEAN
#define UNICODE
#define _UNICODE
#include <windows.h>
#include <tlhelp32.h>
#include <stdarg.h>
#include <stdio.h>
#include <wchar.h>

#define APP_TITLE        L"MH Wilds 離線版"
#define GAME_EXE_NAME    L"MonsterHunterWilds.exe"
#define LOADER_EXE_NAME  L"inject_launcher.exe"
#define APP_ID_DIR       L"3065170"
#define LOADER_TIMEOUT_MS   120000
#define PROCESS_WAIT_MS     30000
#define WINDOW_WAIT_MS      (5 * 60 * 1000)
#define POLL_MS             1000
#define BACKUP_DIR_NAME     L"save_backups"

static wchar_t g_here[MAX_PATH];
static wchar_t g_modDir[MAX_PATH];
static wchar_t g_logPath[MAX_PATH];

/* ------------------------------------------------------------------ log */

static void log_line(const wchar_t *fmt, ...)
{
    wchar_t msg[2048];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf(msg, 2047, fmt, ap);
    va_end(ap);
    msg[2047] = 0;

    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t line[2200];
    _snwprintf(line, 2199, L"[%04u-%02u-%02u %02u:%02u:%02u] %ls\r\n",
               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, msg);
    line[2199] = 0;

    char utf8[6600];
    int n = WideCharToMultiByte(CP_UTF8, 0, line, -1, utf8, sizeof(utf8), NULL, NULL);
    if (n <= 1) return;

    HANDLE h = CreateFileW(g_logPath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    if (GetFileSize(h, NULL) == 0) {
        static const unsigned char bom[3] = {0xEF, 0xBB, 0xBF};
        DWORD w; WriteFile(h, bom, 3, &w, NULL);
    }
    DWORD written;
    WriteFile(h, utf8, (DWORD)(n - 1), &written, NULL);
    CloseHandle(h);
}

static int msg_box(const wchar_t *text, UINT flags)
{
    return MessageBoxW(NULL, text, APP_TITLE, flags | MB_SETFOREGROUND | MB_TOPMOST);
}

/* Non-blocking warning, so the main thread keeps waiting for the game. */
static DWORD WINAPI warn_thread(LPVOID p)
{
    msg_box((const wchar_t *)p, MB_OK | MB_ICONWARNING);
    HeapFree(GetProcessHeap(), 0, p);
    return 0;
}

static void warn_async(const wchar_t *text)
{
    size_t bytes = (wcslen(text) + 1) * sizeof(wchar_t);
    wchar_t *copy = (wchar_t *)HeapAlloc(GetProcessHeap(), 0, bytes);
    if (!copy) return;
    memcpy(copy, text, bytes);
    HANDLE t = CreateThread(NULL, 0, warn_thread, copy, 0, NULL);
    if (t) CloseHandle(t); else HeapFree(GetProcessHeap(), 0, copy);
}

/* ------------------------------------------------------------ helpers */

static BOOL file_exists(const wchar_t *path)
{
    DWORD a = GetFileAttributesW(path);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static BOOL dir_exists(const wchar_t *path)
{
    DWORD a = GetFileAttributesW(path);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

/* Returns the PID of the first running process with this exe name, or 0. */
static DWORD find_process(const wchar_t *exeName)
{
    DWORD pid = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe;
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, exeName) == 0) { pid = pe.th32ProcessID; break; }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return pid;
}

static int kill_all(const wchar_t *exeName)
{
    int killed = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe;
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, exeName) == 0) {
                HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, pe.th32ProcessID);
                if (h) {
                    if (TerminateProcess(h, 1)) killed++;
                    CloseHandle(h);
                }
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return killed;
}

/* Non-blocking "force close?" question (default: No). The main thread keeps
   waiting for the game; if the game ends on its own the launcher exits and the
   question disappears with it. */
typedef struct { DWORD pid; wchar_t text[600]; } KillAsk;

static DWORD WINAPI ask_kill_thread(LPVOID p)
{
    KillAsk *ask = (KillAsk *)p;
    int r = msg_box(ask->text, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
    if (r == IDYES) {
        HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, ask->pid);
        BOOL ok = h && TerminateProcess(h, 1);
        if (h) CloseHandle(h);
        kill_all(LOADER_EXE_NAME);
        log_line(ok ? L"使用者選擇強制關閉，已結束遊戲程序。"
                    : L"使用者選擇強制關閉，但無法結束遊戲程序。");
        if (!ok)
            msg_box(L"無法結束 MonsterHunterWilds.exe。\n請到工作管理員的「詳細資料」頁手動結束。",
                    MB_OK | MB_ICONERROR);
    } else {
        log_line(L"使用者選擇繼續等待。");
    }
    HeapFree(GetProcessHeap(), 0, ask);
    return 0;
}

static void ask_kill_async(DWORD pid, const wchar_t *text)
{
    KillAsk *ask = (KillAsk *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(KillAsk));
    if (!ask) return;
    ask->pid = pid;
    wcsncpy(ask->text, text, 599);
    HANDLE t = CreateThread(NULL, 0, ask_kill_thread, ask, 0, NULL);
    if (t) CloseHandle(t); else HeapFree(GetProcessHeap(), 0, ask);
}

typedef struct { DWORD pid; BOOL found; } WinSearch;

static BOOL CALLBACK enum_win(HWND hwnd, LPARAM lp)
{
    WinSearch *ws = (WinSearch *)lp;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == ws->pid && IsWindowVisible(hwnd) && GetWindow(hwnd, GW_OWNER) == NULL) {
        ws->found = TRUE;
        return FALSE;
    }
    return TRUE;
}

static BOOL has_visible_window(DWORD pid)
{
    WinSearch ws = { pid, FALSE };
    EnumWindows(enum_win, (LPARAM)&ws);
    return ws.found;
}

/* ---------------------------------------------------------- save check */

#define MAX_SAVE_DIRS 16
typedef struct {
    wchar_t path[MAX_PATH];
    ULONGLONG newest;   /* FILETIME as 64-bit */
    int files;
} SaveDir;

static void scan_dir(const wchar_t *dir, ULONGLONG *newest, int *files, int depth)
{
    if (depth > 4) return;
    wchar_t pattern[MAX_PATH];
    _snwprintf(pattern, MAX_PATH - 1, L"%ls\\*", dir);
    pattern[MAX_PATH - 1] = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            wchar_t sub[MAX_PATH];
            _snwprintf(sub, MAX_PATH - 1, L"%ls\\%ls", dir, fd.cFileName);
            sub[MAX_PATH - 1] = 0;
            scan_dir(sub, newest, files, depth + 1);
        } else {
            ULONGLONG t = ((ULONGLONG)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime;
            if (t > *newest) *newest = t;
            (*files)++;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

static BOOL get_steam_path(wchar_t *out, DWORD cch)
{
    DWORD bytes = cch * sizeof(wchar_t);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath",
                     RRF_RT_REG_SZ, NULL, out, &bytes) == ERROR_SUCCESS) return TRUE;
    bytes = cch * sizeof(wchar_t);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam", L"InstallPath",
                     RRF_RT_REG_SZ, NULL, out, &bytes) == ERROR_SUCCESS) return TRUE;
    bytes = cch * sizeof(wchar_t);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Valve\\Steam", L"InstallPath",
                     RRF_RT_REG_SZ, NULL, out, &bytes) == ERROR_SUCCESS) return TRUE;
    return FALSE;
}

/* Finds every existing save folder: <Steam>\userdata\<id>\3065170\remote\win64_save
   plus the package fallback <demo>\mhws_offline_save\3065170\remote\win64_save. */
static int collect_save_dirs(SaveDir *dirs)
{
    int n = 0;
    wchar_t steam[MAX_PATH];
    if (get_steam_path(steam, MAX_PATH)) {
        for (wchar_t *c = steam; *c; c++) if (*c == L'/') *c = L'\\';
        wchar_t pattern[MAX_PATH];
        _snwprintf(pattern, MAX_PATH - 1, L"%ls\\userdata\\*", steam);
        pattern[MAX_PATH - 1] = 0;
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(pattern, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
                if (fd.cFileName[0] == L'.') continue;
                wchar_t p[MAX_PATH];
                _snwprintf(p, MAX_PATH - 1, L"%ls\\userdata\\%ls\\" APP_ID_DIR L"\\remote\\win64_save",
                           steam, fd.cFileName);
                p[MAX_PATH - 1] = 0;
                if (dir_exists(p) && n < MAX_SAVE_DIRS) {
                    wcsncpy(dirs[n].path, p, MAX_PATH - 1);
                    dirs[n].path[MAX_PATH - 1] = 0;
                    n++;
                }
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
    wchar_t fb[MAX_PATH];
    _snwprintf(fb, MAX_PATH - 1, L"%lsmhws_offline_save\\" APP_ID_DIR L"\\remote\\win64_save", g_here);
    fb[MAX_PATH - 1] = 0;
    if (dir_exists(fb) && n < MAX_SAVE_DIRS) {
        wcsncpy(dirs[n].path, fb, MAX_PATH - 1);
        dirs[n].path[MAX_PATH - 1] = 0;
        n++;
    }
    for (int i = 0; i < n; i++) {
        dirs[i].newest = 0;
        dirs[i].files = 0;
        scan_dir(dirs[i].path, &dirs[i].newest, &dirs[i].files, 0);
    }
    return n;
}

/* -------------------------------------------------------- save backup */

static BOOL is_temp_save(const wchar_t *name)
{
    size_t n = wcslen(name), m = wcslen(L".mhwstmp");
    return n >= m && _wcsicmp(name + n - m, L".mhwstmp") == 0;
}

/* Copies every file under src into dst (created as needed). Returns files copied, -1 on error. */
static int copy_tree(const wchar_t *src, const wchar_t *dst, int depth)
{
    if (depth > 4) return 0;
    if (!CreateDirectoryW(dst, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) return -1;
    wchar_t pattern[MAX_PATH];
    _snwprintf(pattern, MAX_PATH - 1, L"%ls\\*", src);
    pattern[MAX_PATH - 1] = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int copied = 0;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        wchar_t s[MAX_PATH], d[MAX_PATH];
        _snwprintf(s, MAX_PATH - 1, L"%ls\\%ls", src, fd.cFileName); s[MAX_PATH - 1] = 0;
        _snwprintf(d, MAX_PATH - 1, L"%ls\\%ls", dst, fd.cFileName); d[MAX_PATH - 1] = 0;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            int r = copy_tree(s, d, depth + 1);
            if (r < 0) { copied = -1; break; }
            copied += r;
        } else if (!is_temp_save(fd.cFileName)) {
            if (!CopyFileW(s, d, FALSE)) { copied = -1; break; }
            copied++;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return copied;
}

/* Deletes a folder this launcher created (files and sub-folders, max depth 6). */
static void delete_tree(const wchar_t *dir, int depth)
{
    if (depth > 6) return;
    wchar_t pattern[MAX_PATH];
    _snwprintf(pattern, MAX_PATH - 1, L"%ls\\*", dir);
    pattern[MAX_PATH - 1] = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            wchar_t p[MAX_PATH];
            _snwprintf(p, MAX_PATH - 1, L"%ls\\%ls", dir, fd.cFileName); p[MAX_PATH - 1] = 0;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) delete_tree(p, depth + 1);
            else { SetFileAttributesW(p, FILE_ATTRIBUTE_NORMAL); DeleteFileW(p); }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir);
}

/* Backup folder names look like 20261218_213600 (15 chars, digits and one '_'). */
static BOOL is_backup_name(const wchar_t *name)
{
    if (wcslen(name) != 15 || name[8] != L'_') return FALSE;
    for (int i = 0; i < 15; i++) {
        if (i == 8) continue;
        if (name[i] < L'0' || name[i] > L'9') return FALSE;
    }
    return TRUE;
}

static int cmp_names(const void *a, const void *b)
{
    return wcscmp((const wchar_t *)a, (const wchar_t *)b);
}

/* Keeps only the newest `keep` backup folders. */
static void prune_backups(const wchar_t *root, int keep)
{
    static wchar_t names[512][16];
    int n = 0;
    wchar_t pattern[MAX_PATH];
    _snwprintf(pattern, MAX_PATH - 1, L"%ls\\*", root);
    pattern[MAX_PATH - 1] = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
            !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
            is_backup_name(fd.cFileName) && n < 512) {
            wcscpy(names[n++], fd.cFileName);
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    qsort(names, n, sizeof(names[0]), cmp_names);
    for (int i = 0; i + keep < n; i++) {
        wchar_t p[MAX_PATH];
        _snwprintf(p, MAX_PATH - 1, L"%ls\\%ls", root, names[i]); p[MAX_PATH - 1] = 0;
        delete_tree(p, 0);
        log_line(L"已刪除舊的存檔備份：%ls", names[i]);
    }
}

/* <Steam>\userdata\<id>\3065170\remote\win64_save -> "<id>", fallback -> "local". */
static void backup_label(const wchar_t *saveDir, wchar_t *out, size_t cch)
{
    const wchar_t *u = wcsstr(saveDir, L"\\userdata\\");
    if (u) {
        u += 10;
        size_t i = 0;
        while (u[i] && u[i] != L'\\' && i + 1 < cch) { out[i] = u[i]; i++; }
        out[i] = 0;
        if (i) return;
    }
    wcsncpy(out, L"local", cch - 1);
    out[cch - 1] = 0;
}

static void backup_saves(const SaveDir *dirs, int n, int keep)
{
    if (keep <= 0) { log_line(L"自動備份已關閉（BackupKeep=0）。"); return; }
    if (n == 0) return;
    wchar_t root[MAX_PATH], stamp[32], dest[MAX_PATH];
    _snwprintf(root, MAX_PATH - 1, L"%ls\\" BACKUP_DIR_NAME, g_modDir);
    root[MAX_PATH - 1] = 0;
    CreateDirectoryW(root, NULL);
    SYSTEMTIME st;
    GetLocalTime(&st);
    _snwprintf(stamp, 31, L"%04u%02u%02u_%02u%02u%02u",
               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    stamp[31] = 0;
    _snwprintf(dest, MAX_PATH - 1, L"%ls\\%ls", root, stamp);
    dest[MAX_PATH - 1] = 0;
    int total = 0;
    BOOL failed = FALSE;
    for (int i = 0; i < n; i++) {
        if (dirs[i].files == 0) continue;
        wchar_t label[64], d[MAX_PATH];
        backup_label(dirs[i].path, label, 64);
        CreateDirectoryW(dest, NULL);
        _snwprintf(d, MAX_PATH - 1, L"%ls\\%ls", dest, label);
        d[MAX_PATH - 1] = 0;
        int r = copy_tree(dirs[i].path, d, 0);
        if (r < 0) failed = TRUE; else total += r;
    }
    if (failed) {
        log_line(L"存檔備份失敗（%ls）。", dest);
        warn_async(L"啟動前的自動存檔備份失敗，遊戲仍會照常啟動。\n詳情請看 mhws_offline\\launcher.log。");
        return;
    }
    if (total == 0) return;
    log_line(L"已備份 %d 個存檔檔案到 %ls", total, dest);
    prune_backups(root, keep);
}

/* ------------------------------------------------------------- main */

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE hPrev, LPSTR cmdLine, int nShow)
{
    (void)hInst; (void)hPrev; (void)cmdLine; (void)nShow;

    /* Paths */
    DWORD len = GetModuleFileNameW(NULL, g_here, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        MessageBoxW(NULL, L"無法取得啟動器所在的資料夾。", APP_TITLE, MB_OK | MB_ICONERROR);
        return 1;
    }
    wchar_t *slash = wcsrchr(g_here, L'\\');
    if (slash) slash[1] = 0;

    wchar_t gameExe[MAX_PATH] = {0}, loader[MAX_PATH] = {0}, shim[MAX_PATH] = {0}, marker[MAX_PATH] = {0};
    wchar_t shimLog[MAX_PATH] = {0}, iniPath[MAX_PATH] = {0};
    _snwprintf(g_modDir, MAX_PATH - 1, L"%lsmhws_offline", g_here);
    _snwprintf(gameExe, MAX_PATH - 1, L"%ls" GAME_EXE_NAME, g_here);
    _snwprintf(loader, MAX_PATH - 1, L"%ls\\" LOADER_EXE_NAME, g_modDir);
    _snwprintf(shim, MAX_PATH - 1, L"%ls\\mhws_steam_shim.dll", g_modDir);
    _snwprintf(marker, MAX_PATH - 1, L"%ls\\assets\\countries.json", g_modDir);
    _snwprintf(shimLog, MAX_PATH - 1, L"%ls\\steam_shim_calls.log", g_modDir);
    _snwprintf(iniPath, MAX_PATH - 1, L"%ls\\launcher.ini", g_modDir);
    _snwprintf(g_logPath, MAX_PATH - 1, L"%ls\\launcher.log", g_modDir);

    /* 1. Layout */
    if (!file_exists(gameExe) || !file_exists(loader) || !file_exists(shim) || !file_exists(marker)) {
        wchar_t t[1024];
        _snwprintf(t, 1023,
            L"找不到完整的離線包檔案。\n\n"
            L"請把 Start_Offline.exe 放在 demo 根目錄（MonsterHunterWilds.exe 所在的資料夾），"
            L"並確認旁邊有 mhws_offline 資料夾。\n\n目前位置：%ls", g_here);
        t[1023] = 0;
        msg_box(t, MB_OK | MB_ICONERROR);
        return 1;
    }

    int lingerSec = (int)GetPrivateProfileIntW(L"launcher", L"LingerSeconds", 30, iniPath);
    if (lingerSec < 5) lingerSec = 5;
    if (lingerSec > 600) lingerSec = 600;
    int backupKeep = (int)GetPrivateProfileIntW(L"launcher", L"BackupKeep", 10, iniPath);
    if (backupKeep < 0) backupKeep = 0;
    if (backupKeep > 200) backupKeep = 200;

    log_line(L"======== 啟動 ========");
    log_line(L"遊戲資料夾：%ls", g_here);
    log_line(L"殘留提示秒數：%d，保留備份數：%d", lingerSec, backupKeep);

    /* 2. Leftover game from an earlier launch */
    if (find_process(GAME_EXE_NAME)) {
        log_line(L"啟動前發現 MonsterHunterWilds.exe 仍在執行。");
        int r = msg_box(L"上次的 MonsterHunterWilds.exe 還在背景執行。\n\n"
                        L"要強制關閉它，再啟動遊戲嗎？\n"
                        L"（如果你其實還在玩，請按「否」，從遊戲選單正常退出）",
                        MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
        if (r != IDYES) { log_line(L"使用者選擇不關閉，取消啟動。"); return 1; }
        kill_all(LOADER_EXE_NAME);
        kill_all(GAME_EXE_NAME);
        BOOL gone = FALSE;
        for (int i = 0; i < 20 && !gone; i++) { Sleep(500); gone = !find_process(GAME_EXE_NAME); }
        if (!gone) {
            log_line(L"無法關閉殘留的 MonsterHunterWilds.exe。");
            msg_box(L"無法關閉殘留的 MonsterHunterWilds.exe。\n請到工作管理員的「詳細資料」頁手動結束後再試。",
                    MB_OK | MB_ICONERROR);
            return 1;
        }
        log_line(L"已關閉殘留的遊戲程序。");
    }

    /* 3. Save folders before playing */
    SaveDir before[MAX_SAVE_DIRS];
    int nBefore = collect_save_dirs(before);
    if (nBefore == 0) log_line(L"目前沒有找到存檔資料夾（第一次玩是正常的）。");
    for (int i = 0; i < nBefore; i++)
        log_line(L"存檔資料夾：%ls（%d 個檔案）", before[i].path, before[i].files);
    backup_saves(before, nBefore, backupKeep);
    FILETIME ftStart;
    GetSystemTimeAsFileTime(&ftStart);
    ULONGLONG sessionStart = ((ULONGLONG)ftStart.dwHighDateTime << 32) | ftStart.dwLowDateTime;

    /* 4. Start the loader, same as the original Play_Offline.exe */
    DeleteFileW(shimLog);
    wchar_t cmd[4 * MAX_PATH + 32];
    _snwprintf(cmd, 4 * MAX_PATH + 31, L"\"%ls\" \"%ls\" \"%ls\" \"%ls\"", loader, gameExe, shim, shimLog);
    cmd[4 * MAX_PATH + 31] = 0;

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    ZeroMemory(&pi, sizeof(pi));
    ULONGLONG t0 = GetTickCount64();
    if (!CreateProcessW(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, g_here, &si, &pi)) {
        DWORD e = GetLastError();
        log_line(L"無法啟動 inject_launcher.exe，錯誤碼 %lu。", e);
        wchar_t t[512];
        _snwprintf(t, 511, L"無法啟動離線載入程式（inject_launcher.exe）。\n錯誤碼：%lu", e);
        t[511] = 0;
        msg_box(t, MB_OK | MB_ICONERROR);
        return 1;
    }
    CloseHandle(pi.hThread);
    log_line(L"已啟動 inject_launcher.exe（PID %lu）。", pi.dwProcessId);

    DWORD w = WaitForSingleObject(pi.hProcess, LOADER_TIMEOUT_MS);
    if (w == WAIT_TIMEOUT) {
        CloseHandle(pi.hProcess);
        log_line(L"inject_launcher.exe 超過 120 秒沒有完成。");
        wchar_t t[1024];
        _snwprintf(t, 1023, L"離線載入程式超過 120 秒沒有完成。\n\n紀錄：%ls\n%ls", g_logPath, shimLog);
        t[1023] = 0;
        msg_box(t, MB_OK | MB_ICONERROR);
        return 1;
    }
    DWORD loaderCode = 0;
    GetExitCodeProcess(pi.hProcess, &loaderCode);
    CloseHandle(pi.hProcess);
    log_line(L"inject_launcher.exe 結束，代碼 %lu，耗時 %llu 秒。", loaderCode, (GetTickCount64() - t0) / 1000);
    if (loaderCode != 0) {
        wchar_t t[1024];
        _snwprintf(t, 1023,
            L"遊戲啟動失敗（載入程式代碼 %lu）。\n\n請確認 demo 資料夾裡的 steam_api64.dll 是原版檔案。\n\n紀錄：%ls\n%ls",
            loaderCode, g_logPath, shimLog);
        t[1023] = 0;
        msg_box(t, MB_OK | MB_ICONERROR);
        return 1;
    }

    /* 5. Game process */
    DWORD gamePid = 0;
    for (DWORD waited = 0; waited < PROCESS_WAIT_MS && !gamePid; waited += 500) {
        gamePid = find_process(GAME_EXE_NAME);
        if (!gamePid) Sleep(500);
    }
    HANDLE hGame = gamePid ? OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, gamePid) : NULL;
    if (!hGame) {
        log_line(L"載入程式完成，但找不到執行中的遊戲程序。");
        wchar_t t[1024];
        _snwprintf(t, 1023, L"遊戲沒有成功啟動：找不到 MonsterHunterWilds.exe。\n\n紀錄：%ls\n%ls", g_logPath, shimLog);
        t[1023] = 0;
        msg_box(t, MB_OK | MB_ICONERROR);
        return 1;
    }
    log_line(L"遊戲已啟動（PID %lu）。", gamePid);

    /* 6. Wait for the window (the wait also returns at once if the game exits) */
    ULONGLONG tStart = GetTickCount64();
    BOOL sawWindow = FALSE, exited = FALSE;
    while (GetTickCount64() - tStart < WINDOW_WAIT_MS) {
        if (WaitForSingleObject(hGame, POLL_MS) == WAIT_OBJECT_0) { exited = TRUE; break; }
        if (has_visible_window(gamePid)) { sawWindow = TRUE; break; }
    }
    if (sawWindow) {
        log_line(L"遊戲視窗已出現（%llu 秒）。", (GetTickCount64() - tStart) / 1000);
    } else if (!exited) {
        log_line(L"5 分鐘內沒有出現遊戲視窗，繼續等待遊戲結束。");
        ask_kill_async(gamePid,
                       L"遊戲程序已啟動，但 5 分鐘內沒有出現遊戲視窗，可能卡在啟動階段。\n\n"
                       L"要強制關閉遊戲嗎？\n"
                       L"（按「否」會繼續等待）");
    }

    /* 7. Wait for exit; warn once if the window is gone but the process stays */
    ULONGLONG windowGoneAt = 0;
    BOOL warned = FALSE;
    while (!exited) {
        if (WaitForSingleObject(hGame, POLL_MS) == WAIT_OBJECT_0) { exited = TRUE; break; }
        if (!sawWindow) {
            if (has_visible_window(gamePid)) { sawWindow = TRUE; log_line(L"遊戲視窗已出現。"); }
            continue;
        }
        if (has_visible_window(gamePid)) { windowGoneAt = 0; continue; }
        if (windowGoneAt == 0) { windowGoneAt = GetTickCount64(); log_line(L"遊戲視窗已關閉，等待程序結束。"); }
        if (!warned && GetTickCount64() - windowGoneAt >= (ULONGLONG)lingerSec * 1000) {
            warned = TRUE;
            log_line(L"視窗關閉 %d 秒後程序仍未結束，已提示使用者。", lingerSec);
            wchar_t t[512];
            _snwprintf(t, 511,
                L"遊戲視窗已關閉 %d 秒，但 MonsterHunterWilds.exe 仍在背景執行，可能卡住了。\n\n"
                L"要強制關閉嗎？（未存檔的進度會遺失）\n"
                L"按「否」會繼續等它自己結束。",
                lingerSec);
            t[511] = 0;
            ask_kill_async(gamePid, t);
        }
    }

    /* 8. Exit code */
    DWORD gameCode = 0;
    GetExitCodeProcess(hGame, &gameCode);
    CloseHandle(hGame);
    if (windowGoneAt)
        log_line(L"遊戲程序在視窗關閉後 %llu 秒結束。", (GetTickCount64() - windowGoneAt) / 1000);
    if (gameCode == 0) {
        log_line(L"遊戲正常結束（代碼 0）。");
    } else if (gameCode >= 0xC0000000UL) {
        log_line(L"遊戲異常結束（代碼 0x%08lX）。", gameCode);
        wchar_t t[1024];
        _snwprintf(t, 1023, L"遊戲異常結束（代碼 0x%08lX）。\n\n紀錄：%ls\n%ls", gameCode, g_logPath, shimLog);
        t[1023] = 0;
        msg_box(t, MB_OK | MB_ICONERROR);
    } else {
        log_line(L"遊戲結束，代碼 %lu（0x%08lX）。", gameCode, gameCode);
    }

    /* 9. Saves */
    SaveDir after[MAX_SAVE_DIRS];
    int nAfter = collect_save_dirs(after);
    BOOL updated = FALSE;
    for (int i = 0; i < nAfter; i++) {
        if (after[i].newest > sessionStart) {
            updated = TRUE;
            log_line(L"存檔已更新：%ls（%d 個檔案）", after[i].path, after[i].files);
        }
    }
    if (!updated) log_line(L"這次遊戲期間沒有偵測到存檔更新。");
    log_line(L"======== 結束 ========");
    return 0;
}
