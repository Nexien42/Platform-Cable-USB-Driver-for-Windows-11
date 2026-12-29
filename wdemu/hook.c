/*
 * hook.c - DllMain, import-table hooks, logging and the trace (pass-through) mode.
 *
 * Hooks are installed by rewriting import address table entries of every module that
 * is not part of Windows itself (System32), including MSVCR90 in WinSxS, whose
 * _spawnv is how ISE's exec loader starts the real iMPACT process. Modules loaded
 * later are patched from an ntdll DLL-load notification and again after every
 * LoadLibrary* call made by a patched module returns. GetProcAddress is hooked too,
 * so dynamically resolved pointers to hooked functions point at the hooks.
 *
 * Environment:
 *   XPCWD_MODE=trace    pass everything to the real windrvr6.sys and log it
 *   XPCWD_VERBOSE=1     log every emulated ioctl
 *   XPCWD_LOG=<file>    log file (default %LOCALAPPDATA%\XilinxFwLoader\wdemu.log)
 *   XPCWD_SIMULATE_NO_JUNGO=1   pretend the Jungo drivers are not installed (testing)
 */
#include "wdemu.h"
#include <psapi.h>
#include <ctype.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <wchar.h>

int g_trace;
int g_verbose;

static HMODULE g_self;
static wchar_t g_selfPath[MAX_PATH];
static wchar_t g_sysDir[MAX_PATH];
static size_t g_sysDirLen;
static CRITICAL_SECTION g_logLock, g_patchLock, g_handleLock;
static HANDLE g_log = INVALID_HANDLE_VALUE;

/* ------------------------------------------------------------------ logging */

static void LogWrite(const char *s, size_t n)
{
    DWORD w;
    if (g_log == INVALID_HANDLE_VALUE) return;
    WriteFile(g_log, s, (DWORD)n, &w, NULL);
}

void Log(const char *fmt, ...)
{
    char buf[2048];
    SYSTEMTIME t;
    va_list ap;
    int n, m;
    GetLocalTime(&t);
    n = _snprintf(buf, sizeof buf, "%02u:%02u:%02u.%03u [%5lu/%5lu] ", t.wHour, t.wMinute, t.wSecond,
                  t.wMilliseconds, GetCurrentProcessId(), GetCurrentThreadId());
    va_start(ap, fmt);
    m = _vsnprintf(buf + n, sizeof buf - n - 3, fmt, ap);
    va_end(ap);
    if (m < 0) m = (int)(sizeof buf - n - 3);
    n += m;
    buf[n++] = '\r';
    buf[n++] = '\n';
    EnterCriticalSection(&g_logLock);
    LogWrite(buf, n);
    LeaveCriticalSection(&g_logLock);
}

void LogHex(const char *label, const void *p, size_t n)
{
    static const char hx[] = "0123456789ABCDEF";
    const unsigned char *b = (const unsigned char *)p;
    size_t i, j, cap = 16 * 1024;
    char *out, *o;
    if (!p) { Log("%s: (null)", label); return; }
    if (n > cap) n = cap;
    out = (char *)HeapAlloc(GetProcessHeap(), 0, 64 + (n / 16 + 1) * 80);
    if (!out) return;
    o = out + sprintf(out, "      %s (%u bytes):\r\n", label, (unsigned)n);
    for (i = 0; i < n; i += 16) {
        o += sprintf(o, "        %04X ", (unsigned)i);
        for (j = 0; j < 16; j++) {
            if (i + j < n) { *o++ = hx[b[i + j] >> 4]; *o++ = hx[b[i + j] & 15]; *o++ = ' '; }
            else { *o++ = ' '; *o++ = ' '; *o++ = ' '; }
        }
        *o++ = ' ';
        for (j = 0; j < 16 && i + j < n; j++) *o++ = (b[i + j] >= 32 && b[i + j] < 127) ? (char)b[i + j] : '.';
        *o++ = '\r'; *o++ = '\n';
    }
    EnterCriticalSection(&g_logLock);
    LogWrite(out, o - out);
    LeaveCriticalSection(&g_logLock);
    HeapFree(GetProcessHeap(), 0, out);
}

static void OpenLog(void)
{
    wchar_t path[MAX_PATH], dir[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"XPCWD_LOG", path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        n = GetEnvironmentVariableW(L"LOCALAPPDATA", dir, MAX_PATH);
        if (n == 0 || n >= MAX_PATH - 40) return;
        wcscat(dir, L"\\XilinxFwLoader");
        CreateDirectoryW(dir, NULL);
        _snwprintf(path, MAX_PATH, L"%s\\wdemu.log", dir);
        /* keep the log bounded: start over once it passes 4 MB */
        {
            WIN32_FILE_ATTRIBUTE_DATA fa;
            if (GetFileAttributesExW(path, GetFileExInfoStandard, &fa) && (fa.nFileSizeHigh || fa.nFileSizeLow > 4u << 20)) {
                wchar_t old[MAX_PATH];
                _snwprintf(old, MAX_PATH, L"%s.1", path);
                MoveFileExW(path, old, MOVEFILE_REPLACE_EXISTING);
            }
        }
    }
    g_log = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                        OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
}

/* ------------------------------------------------------------- hook table */

typedef HANDLE (WINAPI *CreateFileA_t)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
typedef HANDLE (WINAPI *CreateFileW_t)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
typedef BOOL (WINAPI *DeviceIoControl_t)(HANDLE, DWORD, LPVOID, DWORD, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
typedef BOOL (WINAPI *CloseHandle_t)(HANDLE);
typedef HMODULE (WINAPI *LoadLibraryA_t)(LPCSTR);
typedef HMODULE (WINAPI *LoadLibraryW_t)(LPCWSTR);
typedef HMODULE (WINAPI *LoadLibraryExA_t)(LPCSTR, HANDLE, DWORD);
typedef HMODULE (WINAPI *LoadLibraryExW_t)(LPCWSTR, HANDLE, DWORD);
typedef FARPROC (WINAPI *GetProcAddress_t)(HMODULE, LPCSTR);
typedef BOOL (WINAPI *CreateProcessA_t)(LPCSTR, LPSTR, LPSECURITY_ATTRIBUTES, LPSECURITY_ATTRIBUTES, BOOL, DWORD,
                                        LPVOID, LPCSTR, LPSTARTUPINFOA, LPPROCESS_INFORMATION);
typedef BOOL (WINAPI *CreateProcessW_t)(LPCWSTR, LPWSTR, LPSECURITY_ATTRIBUTES, LPSECURITY_ATTRIBUTES, BOOL, DWORD,
                                        LPVOID, LPCWSTR, LPSTARTUPINFOW, LPPROCESS_INFORMATION);
typedef SC_HANDLE (WINAPI *OpenSCManagerA_t)(LPCSTR, LPCSTR, DWORD);
typedef SC_HANDLE (WINAPI *OpenServiceA_t)(SC_HANDLE, LPCSTR, DWORD);
typedef BOOL (WINAPI *QueryServiceStatus_t)(SC_HANDLE, LPSERVICE_STATUS);
typedef BOOL (WINAPI *StartServiceA_t)(SC_HANDLE, DWORD, LPCSTR *);
typedef SC_HANDLE (WINAPI *CreateServiceA_t)(SC_HANDLE, LPCSTR, LPCSTR, DWORD, DWORD, DWORD, DWORD, LPCSTR, LPCSTR,
                                            LPDWORD, LPCSTR, LPCSTR, LPCSTR);
typedef LSTATUS (WINAPI *RegOpenKeyExA_t)(HKEY, LPCSTR, DWORD, REGSAM, PHKEY);
typedef DWORD (WINAPI *GetFileVersionInfoSizeA_t)(LPCSTR, LPDWORD);
typedef BOOL (WINAPI *GetFileVersionInfoA_t)(LPCSTR, DWORD, DWORD, LPVOID);
typedef HANDLE (WINAPI *FindFirstFileA_t)(LPCSTR, LPWIN32_FIND_DATAA);

static CreateFileA_t Real_CreateFileA;
static CreateFileW_t Real_CreateFileW;
static DeviceIoControl_t Real_DeviceIoControl;
static CloseHandle_t Real_CloseHandle;
static LoadLibraryA_t Real_LoadLibraryA;
static LoadLibraryW_t Real_LoadLibraryW;
static LoadLibraryExA_t Real_LoadLibraryExA;
static LoadLibraryExW_t Real_LoadLibraryExW;
static GetProcAddress_t Real_GetProcAddress;
static CreateProcessA_t Real_CreateProcessA;
static CreateProcessW_t Real_CreateProcessW;
static OpenSCManagerA_t Real_OpenSCManagerA;
static OpenServiceA_t Real_OpenServiceA;
static QueryServiceStatus_t Real_QueryServiceStatus;
static StartServiceA_t Real_StartServiceA;
static CreateServiceA_t Real_CreateServiceA;
static RegOpenKeyExA_t Real_RegOpenKeyExA;
static GetFileVersionInfoSizeA_t Real_GetFileVersionInfoSizeA;
static GetFileVersionInfoA_t Real_GetFileVersionInfoA;
static FindFirstFileA_t Real_FindFirstFileA;

/* ------------------------------------------------------- WINDRVR6 handles */

#define MAX_WD_HANDLES 64
static HANDLE g_wdHandles[MAX_WD_HANDLES];

static BOOL IsWdHandle(HANDLE h)
{
    int i;
    BOOL found = FALSE;
    if (h == NULL || h == INVALID_HANDLE_VALUE) return FALSE;
    EnterCriticalSection(&g_handleLock);
    for (i = 0; i < MAX_WD_HANDLES; i++)
        if (g_wdHandles[i] == h) { found = TRUE; break; }
    LeaveCriticalSection(&g_handleLock);
    return found;
}

static void AddWdHandle(HANDLE h)
{
    int i;
    EnterCriticalSection(&g_handleLock);
    for (i = 0; i < MAX_WD_HANDLES; i++)
        if (!g_wdHandles[i]) { g_wdHandles[i] = h; break; }
    LeaveCriticalSection(&g_handleLock);
}

static BOOL RemoveWdHandle(HANDLE h)
{
    int i;
    BOOL found = FALSE;
    EnterCriticalSection(&g_handleLock);
    for (i = 0; i < MAX_WD_HANDLES; i++)
        if (g_wdHandles[i] == h) { g_wdHandles[i] = NULL; found = TRUE; break; }
    LeaveCriticalSection(&g_handleLock);
    return found;
}

static BOOL IsWinDriverNameA(const char *n)
{
    size_t len;
    if (!n) return FALSE;
    len = strlen(n);
    return len >= 8 && _stricmp(n + len - 8, "WINDRVR6") == 0 && (len == 8 || n[len - 9] == '\\');
}

static BOOL IsWinDriverNameW(const wchar_t *n)
{
    size_t len;
    if (!n) return FALSE;
    len = wcslen(n);
    return len >= 8 && _wcsicmp(n + len - 8, L"WINDRVR6") == 0 && (len == 8 || n[len - 9] == L'\\');
}

/* ------------------------------------------------------------- trace dump */

static size_t ReadableSpan(const void *p, size_t want)
{
    MEMORY_BASIC_INFORMATION mbi;
    size_t avail;
    ULONG_PTR a = (ULONG_PTR)p;
    if (a < 0x10000 || a > 0x7FFFFFFEFFFFull) return 0;
    if (!VirtualQuery(p, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) return 0;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return 0;
    if (!(mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                         PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))) return 0;
    avail = (size_t)((BYTE *)mbi.BaseAddress + mbi.RegionSize - (BYTE *)p);
    return avail < want ? avail : want;
}

static void DumpPointees(const char *when, const void *in, DWORD inSize)
{
    DWORD off;
    char label[96];
    for (off = 0; off + 8 <= inSize && off < 1024; off += 8) {
        const void *ptr = *(const void *const *)((const BYTE *)in + off);
        size_t n = ReadableSpan(ptr, 1024);
        if (n) {
            _snprintf(label, sizeof label, "%s *(+0x%X) = %p", when, off, ptr);
            LogHex(label, ptr, n);
        }
    }
}

static DWORD g_ioctlSeq;

static BOOL TraceIoctl(HANDLE h, DWORD code, LPVOID in, DWORD inSize, LPVOID out, DWORD outSize, LPDWORD ret,
                       LPOVERLAPPED ov)
{
    DWORD seq = InterlockedIncrement((LONG *)&g_ioctlSeq), err, t0, ms;
    BOOL ok;
    Log("#%lu ioctl 0x%08lX (func 0x%03lX) h=%p in=%p/%lu out=%p/%lu ov=%p", seq, code, (code >> 2) & 0xFFF, h, in,
        inSize, out, outSize, ov);
    if (in && inSize) {
        LogHex("in before", in, ReadableSpan(in, inSize));
        DumpPointees("before", in, inSize);
    }
    t0 = GetTickCount();
    ok = Real_DeviceIoControl(h, code, in, inSize, out, outSize, ret, ov);
    err = GetLastError();
    ms = GetTickCount() - t0;
    Log("#%lu -> ok=%d err=%lu ret=%lu (%lu ms)", seq, ok, ok ? 0 : err, ret ? *ret : 0, ms);
    if (in && inSize) {
        LogHex("in after", in, ReadableSpan(in, inSize));
        DumpPointees("after", in, inSize);
    }
    if (out && outSize) LogHex("out after", out, ReadableSpan(out, outSize));
    SetLastError(err);
    return ok;
}

/* ------------------------------------------------------------------ hooks */

static HANDLE WINAPI Hook_CreateFileA(LPCSTR name, DWORD acc, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp,
                                      DWORD flags, HANDLE tmpl)
{
    HANDLE h;
    DWORD err;
    if (!IsWinDriverNameA(name)) return Real_CreateFileA(name, acc, share, sa, disp, flags, tmpl);
    if (g_trace) {
        h = Real_CreateFileA(name, acc, share, sa, disp, flags, tmpl);
        err = GetLastError();
        Log("CreateFileA(\"%s\", acc=0x%lX, share=0x%lX, disp=%lu, flags=0x%lX) -> %p (err %lu)", name, acc, share,
            disp, flags, h, h == INVALID_HANDLE_VALUE ? err : 0);
        if (h != INVALID_HANDLE_VALUE) AddWdHandle(h);
        SetLastError(err);
        return h;
    }
    /* emulated: any real kernel object works as the handle; an unnamed event is cheap */
    h = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!h) return INVALID_HANDLE_VALUE;
    AddWdHandle(h);
    Emu_OnOpen(h);
    SetLastError(0);
    return h;
}

static HANDLE WINAPI Hook_CreateFileW(LPCWSTR name, DWORD acc, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp,
                                      DWORD flags, HANDLE tmpl)
{
    HANDLE h;
    DWORD err;
    if (!IsWinDriverNameW(name)) return Real_CreateFileW(name, acc, share, sa, disp, flags, tmpl);
    if (g_trace) {
        h = Real_CreateFileW(name, acc, share, sa, disp, flags, tmpl);
        err = GetLastError();
        Log("CreateFileW(\"%ls\", acc=0x%lX, share=0x%lX, disp=%lu, flags=0x%lX) -> %p (err %lu)", name, acc, share,
            disp, flags, h, h == INVALID_HANDLE_VALUE ? err : 0);
        if (h != INVALID_HANDLE_VALUE) AddWdHandle(h);
        SetLastError(err);
        return h;
    }
    h = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!h) return INVALID_HANDLE_VALUE;
    AddWdHandle(h);
    Emu_OnOpen(h);
    SetLastError(0);
    return h;
}

static BOOL WINAPI Hook_DeviceIoControl(HANDLE h, DWORD code, LPVOID in, DWORD inSize, LPVOID out, DWORD outSize,
                                        LPDWORD ret, LPOVERLAPPED ov)
{
    DWORD status, dummy = 0;
    if (!IsWdHandle(h)) return Real_DeviceIoControl(h, code, in, inSize, out, outSize, ret, ov);
    if (g_trace) return TraceIoctl(h, code, in, inSize, out, outSize, ret, ov);
    /* like windrvr6.sys: the call itself succeeds, the WinDriver status goes to the output buffer */
    status = Emu_Ioctl(h, code, in, inSize, out, outSize, ret ? ret : &dummy);
    if (out && outSize >= sizeof(DWORD)) *(DWORD *)out = status;
    if (ov) {
        ov->Internal = 0;
        ov->InternalHigh = sizeof(DWORD);
        if (ov->hEvent) SetEvent(ov->hEvent);
    }
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

static BOOL WINAPI Hook_CloseHandle(HANDLE h)
{
    if (RemoveWdHandle(h)) {
        if (g_trace) Log("CloseHandle(WINDRVR6 %p)", h);
        else Emu_OnClose(h);
    }
    return Real_CloseHandle(h);
}

static void PatchAllModules(void);

static HMODULE WINAPI Hook_LoadLibraryA(LPCSTR n)
{
    HMODULE m = Real_LoadLibraryA(n);
    PatchAllModules();
    return m;
}

static HMODULE WINAPI Hook_LoadLibraryW(LPCWSTR n)
{
    HMODULE m = Real_LoadLibraryW(n);
    PatchAllModules();
    return m;
}

static HMODULE WINAPI Hook_LoadLibraryExA(LPCSTR n, HANDLE f, DWORD fl)
{
    HMODULE m = Real_LoadLibraryExA(n, f, fl);
    PatchAllModules();
    return m;
}

static HMODULE WINAPI Hook_LoadLibraryExW(LPCWSTR n, HANDLE f, DWORD fl)
{
    HMODULE m = Real_LoadLibraryExW(n, f, fl);
    PatchAllModules();
    return m;
}

static void *HookFor(void *real);

static FARPROC WINAPI Hook_GetProcAddress(HMODULE m, LPCSTR name)
{
    FARPROC p = Real_GetProcAddress(m, name);
    void *hook = p ? HookFor((void *)p) : NULL;
    return hook ? (FARPROC)hook : p;
}

static void InjectChild(PROCESS_INFORMATION *pi, DWORD flags, const char *what)
{
    const char *why;
    wchar_t image[MAX_PATH];
    DWORD n = MAX_PATH;
    /* An Image File Execution Options redirection (install-impact.ps1) may have started our
       launcher instead of the program; the launcher loads the emulator itself. */
    if (QueryFullProcessImageNameW(pi->hProcess, 0, image, &n)) {
        const wchar_t *base = wcsrchr(image, L'\\');
        base = base ? base + 1 : image;
        if (_wcsicmp(base, L"xpcwd-run.exe") == 0 || _wcsicmp(base, L"xpcwd-runw.exe") == 0) {
            if (!(flags & CREATE_SUSPENDED)) ResumeThread(pi->hThread);
            return;
        }
    }
    if (InjectDll(pi->hProcess, pi->hThread, g_selfPath, &why))
        Log("%s: started pid %lu with the emulator loaded", what, pi->dwProcessId);
    else
        Log("%s: pid %lu started WITHOUT the emulator: %s", what, pi->dwProcessId, why);
    if (!(flags & CREATE_SUSPENDED)) ResumeThread(pi->hThread);
}

static BOOL WINAPI Hook_CreateProcessA(LPCSTR app, LPSTR cmd, LPSECURITY_ATTRIBUTES pa, LPSECURITY_ATTRIBUTES ta,
                                       BOOL inherit, DWORD flags, LPVOID env, LPCSTR dir, LPSTARTUPINFOA si,
                                       LPPROCESS_INFORMATION pi)
{
    BOOL ok = Real_CreateProcessA(app, cmd, pa, ta, inherit, flags | CREATE_SUSPENDED, env, dir, si, pi);
    if (ok) {
        Log("CreateProcessA(\"%s\", \"%s\")", app ? app : "", cmd ? cmd : "");
        InjectChild(pi, flags, "CreateProcessA");
    }
    return ok;
}

static BOOL WINAPI Hook_CreateProcessW(LPCWSTR app, LPWSTR cmd, LPSECURITY_ATTRIBUTES pa, LPSECURITY_ATTRIBUTES ta,
                                       BOOL inherit, DWORD flags, LPVOID env, LPCWSTR dir, LPSTARTUPINFOW si,
                                       LPPROCESS_INFORMATION pi)
{
    BOOL ok = Real_CreateProcessW(app, cmd, pa, ta, inherit, flags | CREATE_SUSPENDED, env, dir, si, pi);
    if (ok) {
        Log("CreateProcessW(\"%ls\", \"%ls\")", app ? app : L"", cmd ? cmd : L"");
        InjectChild(pi, flags, "CreateProcessW");
    }
    return ok;
}

/* --- what iMPACT checks about its drivers before it opens \\.\WINDRVR6 ---
 *
 * Before touching the cable iMPACT looks at the WinDriver6 service (OpenServiceA +
 * QueryServiceStatus, StartServiceA/CreateServiceA if it is missing or stopped), its
 * registry key, the version resources of windrvr6.sys and xusb_xlp.sys in
 * System32\drivers (compared with the copies in ISE's bin\nt64), and
 * FindFirstFileA("...\drivers\xusb*.sys"). With Memory Integrity on, the Jungo drivers
 * are removed or cannot load, so in emulation mode those checks are answered as if the
 * driver were installed and running: the service reports SERVICE_RUNNING, the key reads
 * back the usual values, and file lookups in System32\drivers fall back to ISE's own
 * copies. Nothing is ever installed or started for real.
 *
 * XPCWD_SIMULATE_NO_JUNGO=1 makes the real items look absent, to test that path while
 * the Jungo drivers are still installed. */

static int g_simNoJungo;
static char g_iseBinA[MAX_PATH];            /* folder of the main executable, with trailing '\' */
static int g_fakeServiceTag, g_fakeKeyTag;
#define FAKE_SERVICE ((SC_HANDLE)&g_fakeServiceTag)
#define FAKE_KEY ((HKEY)&g_fakeKeyTag)
#define MAX_SVC 16
static SC_HANDLE g_wdService[MAX_SVC];      /* real handles to the WinDriver6 service */

typedef BOOL (WINAPI *CloseServiceHandle_t)(SC_HANDLE);
typedef LSTATUS (WINAPI *RegQueryValueExA_t)(HKEY, LPCSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
typedef LSTATUS (WINAPI *RegCloseKey_t)(HKEY);
static CloseServiceHandle_t Real_CloseServiceHandle;
static RegQueryValueExA_t Real_RegQueryValueExA;
static RegCloseKey_t Real_RegCloseKey;

static BOOL EndsWithI(const char *s, const char *suffix)
{
    size_t a, b;
    if (!s) return FALSE;
    a = strlen(s); b = strlen(suffix);
    return a >= b && _stricmp(s + a - b, suffix) == 0;
}

static const char *BaseNameA(const char *p)
{
    const char *b = p;
    for (; *p; p++)
        if (*p == '\\' || *p == '/') b = p + 1;
    return b;
}

static BOOL IsJungoService(LPCSTR name)
{
    return name && (_stricmp(name, "WinDriver6") == 0 || _stricmp(name, "windrvr6") == 0);
}

static BOOL IsJungoServiceKey(LPCSTR sub)
{
    return EndsWithI(sub, "\\Services\\WinDriver6") || EndsWithI(sub, "\\Services\\windrvr6");
}

/* windrvr6.sys / xusb*.sys / xpc4drvr*.sys in a ...\drivers\ folder (also matches patterns) */
static BOOL IsCableDriverPath(LPCSTR p)
{
    char low[MAX_PATH];
    const char *base;
    size_t i;
    if (!p || strlen(p) >= MAX_PATH) return FALSE;
    for (i = 0; p[i]; i++) low[i] = (char)((p[i] == '/') ? '\\' : tolower((unsigned char)p[i]));
    low[i] = 0;
    if (!strstr(low, "\\drivers\\")) return FALSE;
    base = BaseNameA(low);
    return strcmp(base, "windrvr6.sys") == 0 || (strncmp(base, "xusb", 4) == 0 && EndsWithI(base, ".sys")) ||
           strncmp(base, "xpc4drvr", 8) == 0;
}

/* System32\drivers\<name> -> <ISE>\bin\nt64\<name>, or NULL */
static const char *IseCopyOf(LPCSTR p, char *buf)
{
    if (!g_iseBinA[0] || strlen(g_iseBinA) + strlen(BaseNameA(p)) >= MAX_PATH) return NULL;
    strcpy(buf, g_iseBinA);
    strcat(buf, BaseNameA(p));
    return buf;
}

static void RememberService(SC_HANDLE h, BOOL add)
{
    int i;
    EnterCriticalSection(&g_handleLock);
    for (i = 0; i < MAX_SVC; i++) {
        if (add && !g_wdService[i]) { g_wdService[i] = h; break; }
        if (!add && g_wdService[i] == h) { g_wdService[i] = NULL; break; }
    }
    LeaveCriticalSection(&g_handleLock);
}

static BOOL IsWdService(SC_HANDLE h)
{
    int i;
    BOOL r = FALSE;
    if (h == FAKE_SERVICE) return TRUE;
    EnterCriticalSection(&g_handleLock);
    for (i = 0; i < MAX_SVC; i++)
        if (g_wdService[i] == h) { r = TRUE; break; }
    LeaveCriticalSection(&g_handleLock);
    return r;
}

static SC_HANDLE WINAPI Hook_OpenSCManagerA(LPCSTR m, LPCSTR d, DWORD acc)
{
    SC_HANDLE h = Real_OpenSCManagerA(m, d, acc);
    DWORD err = GetLastError();
    if (g_trace) Log("OpenSCManagerA(acc=0x%lX) -> %p (err %lu)", acc, h, h ? 0 : err);
    SetLastError(err);
    return h;
}

static SC_HANDLE WINAPI Hook_OpenServiceA(SC_HANDLE scm, LPCSTR name, DWORD acc)
{
    SC_HANDLE h;
    DWORD err;
    if (g_simNoJungo && IsJungoService(name)) { h = NULL; err = ERROR_SERVICE_DOES_NOT_EXIST; }
    else { h = Real_OpenServiceA(scm, name, acc); err = GetLastError(); }
    if (IsJungoService(name)) {
        if (h) RememberService(h, TRUE);
        else if (!g_trace) {
            Log("OpenServiceA(\"%s\"): not installed (error %lu); answering as if it were", name, err);
            SetLastError(ERROR_SUCCESS);
            return FAKE_SERVICE;
        }
    }
    if (g_trace) Log("OpenServiceA(\"%s\", acc=0x%lX) -> %p (err %lu)", name ? name : "", acc, h, h ? 0 : err);
    SetLastError(err);
    return h;
}

static BOOL WINAPI Hook_QueryServiceStatus(SC_HANDLE h, LPSERVICE_STATUS st)
{
    BOOL ok;
    DWORD err;
    if (h == FAKE_SERVICE) { ok = FALSE; err = ERROR_INVALID_HANDLE; }
    else { ok = Real_QueryServiceStatus(h, st); err = GetLastError(); }
    if (!g_trace && IsWdService(h) && st && (!ok || st->dwCurrentState != SERVICE_RUNNING)) {
        if (h != FAKE_SERVICE) Log("WinDriver6 service is not running (state %lu); answering RUNNING", ok ? st->dwCurrentState : 0);
        ZeroMemory(st, sizeof *st);
        st->dwServiceType = SERVICE_KERNEL_DRIVER;
        st->dwCurrentState = SERVICE_RUNNING;
        st->dwControlsAccepted = SERVICE_ACCEPT_STOP;
        SetLastError(ERROR_SUCCESS);
        return TRUE;
    }
    if (g_trace) Log("QueryServiceStatus(%p) -> %d state=%lu (err %lu)", h, ok, ok ? st->dwCurrentState : 0, ok ? 0 : err);
    SetLastError(err);
    return ok;
}

static BOOL WINAPI Hook_StartServiceA(SC_HANDLE h, DWORD argc, LPCSTR *argv)
{
    BOOL ok;
    DWORD err;
    if (!g_trace && IsWdService(h)) {
        Log("StartServiceA(WinDriver6) not passed on (emulated)");
        SetLastError(ERROR_SUCCESS);
        return TRUE;
    }
    ok = Real_StartServiceA(h, argc, argv);
    err = GetLastError();
    if (g_trace) Log("StartServiceA(%p) -> %d (err %lu)", h, ok, ok ? 0 : err);
    SetLastError(err);
    return ok;
}

static SC_HANDLE WINAPI Hook_CreateServiceA(SC_HANDLE scm, LPCSTR name, LPCSTR disp, DWORD acc, DWORD type,
                                            DWORD start, DWORD errc, LPCSTR bin, LPCSTR grp, LPDWORD tag, LPCSTR deps,
                                            LPCSTR user, LPCSTR pw)
{
    SC_HANDLE h;
    DWORD err;
    if (!g_trace && IsJungoService(name)) {
        /* never (re)install the HVCI-incompatible kernel driver */
        Log("CreateServiceA(\"%s\", \"%s\") not passed on (emulated)", name, bin ? bin : "");
        SetLastError(ERROR_SUCCESS);
        return FAKE_SERVICE;
    }
    h = Real_CreateServiceA(scm, name, disp, acc, type, start, errc, bin, grp, tag, deps, user, pw);
    err = GetLastError();
    Log("CreateServiceA(\"%s\", bin=\"%s\") -> %p (err %lu)", name ? name : "", bin ? bin : "", h, h ? 0 : err);
    SetLastError(err);
    return h;
}

static BOOL WINAPI Hook_CloseServiceHandle(SC_HANDLE h)
{
    if (h == FAKE_SERVICE) return TRUE;
    RememberService(h, FALSE);
    return Real_CloseServiceHandle(h);
}

static LSTATUS WINAPI Hook_RegOpenKeyExA(HKEY root, LPCSTR sub, DWORD opt, REGSAM sam, PHKEY out)
{
    LSTATUS r;
    BOOL jungo = IsJungoServiceKey(sub);
    if (g_simNoJungo && jungo) r = ERROR_FILE_NOT_FOUND;
    else r = Real_RegOpenKeyExA(root, sub, opt, sam, out);
    if (jungo && r != ERROR_SUCCESS && !g_trace && out) {
        Log("RegOpenKeyExA(\"%s\"): missing (%ld); answering with the usual values", sub, r);
        *out = FAKE_KEY;
        return ERROR_SUCCESS;
    }
    if (g_trace) Log("RegOpenKeyExA(%p, \"%s\") -> %ld", root, sub ? sub : "", r);
    return r;
}

static LSTATUS WINAPI Hook_RegQueryValueExA(HKEY k, LPCSTR name, LPDWORD res, LPDWORD type, LPBYTE data, LPDWORD cb)
{
    const char *s = NULL;
    DWORD dw = 0, t, need;
    BOOL isDword = FALSE;
    if (k != FAKE_KEY) return Real_RegQueryValueExA(k, name, res, type, data, cb);
    /* the values the WinDriver6 service key normally has */
    if (!name) return ERROR_FILE_NOT_FOUND;
    if (_stricmp(name, "ImagePath") == 0) s = "\\SystemRoot\\system32\\drivers\\windrvr6.sys";
    else if (_stricmp(name, "DisplayName") == 0) s = "WinDriver6";
    else if (_stricmp(name, "Type") == 0) { dw = SERVICE_KERNEL_DRIVER; isDword = TRUE; }
    else if (_stricmp(name, "Start") == 0) { dw = SERVICE_DEMAND_START; isDword = TRUE; }
    else if (_stricmp(name, "ErrorControl") == 0) { dw = SERVICE_ERROR_NORMAL; isDword = TRUE; }
    else { Log("RegQueryValueExA(WinDriver6 key, \"%s\"): not emulated", name); return ERROR_FILE_NOT_FOUND; }
    t = isDword ? REG_DWORD : (_stricmp(name, "ImagePath") == 0 ? REG_EXPAND_SZ : REG_SZ);
    need = isDword ? sizeof(DWORD) : (DWORD)strlen(s) + 1;
    if (type) *type = t;
    if (!cb) return data ? ERROR_INVALID_PARAMETER : ERROR_SUCCESS;
    if (data && *cb < need) { *cb = need; return ERROR_MORE_DATA; }
    if (data) memcpy(data, isDword ? (const void *)&dw : (const void *)s, need);
    *cb = need;
    return ERROR_SUCCESS;
}

static LSTATUS WINAPI Hook_RegCloseKey(HKEY k)
{
    return k == FAKE_KEY ? ERROR_SUCCESS : Real_RegCloseKey(k);
}

static DWORD WINAPI Hook_GetFileVersionInfoSizeA(LPCSTR f, LPDWORD h)
{
    DWORD r, err;
    char alt[MAX_PATH];
    BOOL drv = IsCableDriverPath(f);
    if (g_simNoJungo && drv) { r = 0; err = ERROR_FILE_NOT_FOUND; }
    else { r = Real_GetFileVersionInfoSizeA(f, h); err = GetLastError(); }
    if (!r && drv && !g_trace && IseCopyOf(f, alt)) {
        r = Real_GetFileVersionInfoSizeA(alt, h);
        err = GetLastError();
        Log("%s is missing; using ISE's %s (%s)", f, alt, r ? "ok" : "also missing");
    }
    if (g_trace) Log("GetFileVersionInfoSizeA(\"%s\") -> %lu (err %lu)", f ? f : "", r, r ? 0 : err);
    SetLastError(err);
    return r;
}

static BOOL WINAPI Hook_GetFileVersionInfoA(LPCSTR f, DWORD h, DWORD len, LPVOID data)
{
    BOOL ok;
    DWORD err;
    char alt[MAX_PATH];
    BOOL drv = IsCableDriverPath(f);
    if (g_simNoJungo && drv) { ok = FALSE; err = ERROR_FILE_NOT_FOUND; }
    else { ok = Real_GetFileVersionInfoA(f, h, len, data); err = GetLastError(); }
    if (!ok && drv && !g_trace && IseCopyOf(f, alt)) {
        ok = Real_GetFileVersionInfoA(alt, h, len, data);
        err = GetLastError();
    }
    if (g_trace) Log("GetFileVersionInfoA(\"%s\") -> %d (err %lu)", f ? f : "", ok, ok ? 0 : err);
    SetLastError(err);
    return ok;
}

static HANDLE WINAPI Hook_FindFirstFileA(LPCSTR pat, LPWIN32_FIND_DATAA fd)
{
    HANDLE h;
    DWORD err;
    char alt[MAX_PATH];
    BOOL drv = IsCableDriverPath(pat);
    if (g_simNoJungo && drv) { h = INVALID_HANDLE_VALUE; err = ERROR_FILE_NOT_FOUND; }
    else { h = Real_FindFirstFileA(pat, fd); err = GetLastError(); }
    if (h == INVALID_HANDLE_VALUE && drv && !g_trace && IseCopyOf(pat, alt)) {
        /* "xusb*.sys": report the Platform Cable USB's own driver, as an installed system would */
        if (strchr(BaseNameA(alt), '*') || strchr(BaseNameA(alt), '?')) {
            char *b = (char *)BaseNameA(alt);
            if (_strnicmp(b, "xusb", 4) == 0) strcpy(b, "xusb_xlp.sys");
        }
        h = Real_FindFirstFileA(alt, fd);
        err = GetLastError();
        Log("no %s; looked in ISE's folder instead (%s)", pat, h == INVALID_HANDLE_VALUE ? "none" : fd->cFileName);
    }
    if (g_trace)
        Log("FindFirstFileA(\"%s\") -> %s (err %lu)", pat ? pat : "", h == INVALID_HANDLE_VALUE ? "none" : fd->cFileName,
            h == INVALID_HANDLE_VALUE ? err : 0);
    SetLastError(err);
    return h;
}

/* iMPACT's "DriverInstaller" copies driver files into System32\drivers when it thinks they
   are missing or outdated (it can only succeed when run as administrator). Never let it put
   the Jungo/Xilinx kernel drivers back. */
typedef BOOL (WINAPI *CopyFileA_t)(LPCSTR, LPCSTR, BOOL);
static CopyFileA_t Real_CopyFileA;
static BOOL WINAPI Hook_CopyFileA(LPCSTR from, LPCSTR to, BOOL failIfExists)
{
    if (!g_trace && IsCableDriverPath(to)) {
        Log("CopyFileA(\"%s\" -> \"%s\") not passed on (emulated)", from ? from : "", to);
        SetLastError(ERROR_SUCCESS);
        return TRUE;
    }
    return Real_CopyFileA(from, to, failIfExists);
}

/* the same existence/version checks done through ISE's C runtime (MSVCR90) */
typedef int (__cdecl *access_t)(const char *, int);
typedef int (__cdecl *stat64i32_t)(const char *, void *);
typedef FILE *(__cdecl *fopen_t)(const char *, const char *);
static access_t Real__access;
static stat64i32_t Real__stat64i32;
static fopen_t Real_fopen;

static int __cdecl Hook__access(const char *p, int mode)
{
    char alt[MAX_PATH];
    BOOL drv = IsCableDriverPath(p);
    int r = (g_simNoJungo && drv) ? -1 : Real__access(p, mode);
    if (r != 0 && drv && !g_trace && !(mode & 2) && IseCopyOf(p, alt)) r = Real__access(alt, mode);
    return r;
}

static int __cdecl Hook__stat64i32(const char *p, void *st)
{
    char alt[MAX_PATH];
    BOOL drv = IsCableDriverPath(p);
    int r = (g_simNoJungo && drv) ? -1 : Real__stat64i32(p, st);
    if (r != 0 && drv && !g_trace && IseCopyOf(p, alt)) r = Real__stat64i32(alt, st);
    return r;
}

static FILE *__cdecl Hook_fopen(const char *p, const char *mode)
{
    char alt[MAX_PATH];
    BOOL drv = IsCableDriverPath(p), reading = mode && mode[0] == 'r' && !strchr(mode, '+');
    FILE *f = (g_simNoJungo && drv && reading) ? NULL : Real_fopen(p, mode);
    if (!f && drv && reading && !g_trace && IseCopyOf(p, alt)) f = Real_fopen(alt, mode);
    return f;
}

typedef struct {
    const char *dll, *name;
    void *hook;
    void **real;
    void *alt;    /* same function as exported by its implementation DLL (kernelbase, sechost, ...) */
    int optional; /* only hooked if the DLL is already loaded (ISE's private C runtime) */
} HOOKDEF;

#define H(dll, fn) { dll, #fn, (void *)Hook_##fn, (void **)&Real_##fn, NULL, 0 }
#define HO(dll, fn) { dll, #fn, (void *)Hook_##fn, (void **)&Real_##fn, NULL, 1 }
static HOOKDEF g_hooks[] = {
    H("kernel32.dll", CreateFileA),     H("kernel32.dll", CreateFileW),     H("kernel32.dll", DeviceIoControl),
    H("kernel32.dll", CloseHandle),     H("kernel32.dll", LoadLibraryA),    H("kernel32.dll", LoadLibraryW),
    H("kernel32.dll", LoadLibraryExA),  H("kernel32.dll", LoadLibraryExW),  H("kernel32.dll", GetProcAddress),
    H("kernel32.dll", CreateProcessA),  H("kernel32.dll", CreateProcessW),  H("kernel32.dll", FindFirstFileA),
    H("kernel32.dll", CopyFileA),
    H("advapi32.dll", OpenSCManagerA),  H("advapi32.dll", OpenServiceA),    H("advapi32.dll", QueryServiceStatus),
    H("advapi32.dll", StartServiceA),   H("advapi32.dll", CreateServiceA),  H("advapi32.dll", RegOpenKeyExA),
    H("advapi32.dll", CloseServiceHandle), H("advapi32.dll", RegQueryValueExA), H("advapi32.dll", RegCloseKey),
    H("version.dll", GetFileVersionInfoSizeA), H("version.dll", GetFileVersionInfoA),
    HO("msvcr90.dll", _access),         HO("msvcr90.dll", _stat64i32),      HO("msvcr90.dll", fopen),
};
#undef H
#undef HO
#define NHOOKS (sizeof g_hooks / sizeof g_hooks[0])

static void *HookFor(void *real)
{
    size_t i;
    if (!real) return NULL;
    for (i = 0; i < NHOOKS; i++)
        if (real == *g_hooks[i].real || (g_hooks[i].alt && real == g_hooks[i].alt)) return g_hooks[i].hook;
    return NULL;
}

static BOOL ResolveHooks(void)
{
    static const char *altDlls[] = { "kernelbase.dll", "sechost.dll", "advapi32.dll", "kernel32.dll" };
    size_t i, j;
    for (i = 0; i < NHOOKS; i++) {
        HMODULE m = g_hooks[i].optional ? GetModuleHandleA(g_hooks[i].dll) : LoadLibraryA(g_hooks[i].dll);
        void *p = m ? (void *)GetProcAddress(m, g_hooks[i].name) : NULL;
        if (!p && g_hooks[i].optional) continue;
        if (!p) { Log("cannot resolve %s!%s", g_hooks[i].dll, g_hooks[i].name); return FALSE; }
        *g_hooks[i].real = p;
        for (j = 0; j < sizeof altDlls / sizeof altDlls[0]; j++) {
            HMODULE a = GetModuleHandleA(altDlls[j]);
            void *q = a ? (void *)GetProcAddress(a, g_hooks[i].name) : NULL;
            if (q && q != p) { g_hooks[i].alt = q; break; }
        }
    }
    return TRUE;
}

/* ------------------------------------------------------------- IAT patching */

static BOOL IsSystemPath(const wchar_t *path, size_t len)
{
    return len >= g_sysDirLen && _wcsnicmp(path, g_sysDir, g_sysDirLen) == 0;
}

static int PatchModule(HMODULE mod)
{
    BYTE *base = (BYTE *)mod;
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)base;
    IMAGE_NT_HEADERS64 *nt;
    IMAGE_DATA_DIRECTORY dir;
    IMAGE_IMPORT_DESCRIPTOR *imp;
    int patched = 0;

    if (mod == g_self || dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    nt = (IMAGE_NT_HEADERS64 *)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return 0;
    dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress || !dir.Size) return 0;

    EnterCriticalSection(&g_patchLock);
    for (imp = (IMAGE_IMPORT_DESCRIPTOR *)(base + dir.VirtualAddress); imp->Name; imp++) {
        IMAGE_THUNK_DATA64 *t;
        if (!imp->FirstThunk) continue;
        for (t = (IMAGE_THUNK_DATA64 *)(base + imp->FirstThunk); t->u1.Function; t++) {
            void *hook = HookFor((void *)(ULONG_PTR)t->u1.Function);
            DWORD old;
            if (!hook) continue;
            if (VirtualProtect(&t->u1.Function, sizeof(ULONGLONG), PAGE_READWRITE, &old)) {
                t->u1.Function = (ULONGLONG)(ULONG_PTR)hook;
                VirtualProtect(&t->u1.Function, sizeof(ULONGLONG), old, &old);
                patched++;
            }
        }
    }
    LeaveCriticalSection(&g_patchLock);
    return patched;
}

/* Modules already handled after their load completed (imports certainly resolved). Keeps
   the rescan after every LoadLibrary cheap in programs that load hundreds of DLLs. */
#define MAX_DONE 2048
static HMODULE g_done[MAX_DONE];
static LONG g_nDone;

static BOOL IsDone(HMODULE m)
{
    LONG i, n = g_nDone;
    for (i = 0; i < n; i++)
        if (g_done[i] == m) return TRUE;
    return FALSE;
}

static void SetDone(HMODULE m, BOOL done)
{
    LONG i;
    EnterCriticalSection(&g_patchLock);
    for (i = 0; i < g_nDone; i++)
        if (g_done[i] == m) {
            if (!done) g_done[i] = g_done[--g_nDone];
            LeaveCriticalSection(&g_patchLock);
            return;
        }
    if (done && g_nDone < MAX_DONE) g_done[g_nDone++] = m;
    LeaveCriticalSection(&g_patchLock);
}

static void PatchAllModules(void)
{
    HMODULE mods[1024];
    DWORD need = 0, i, n;
    wchar_t path[MAX_PATH];
    if (!K32EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &need)) return;
    n = need / sizeof(HMODULE);
    if (n > 1024) n = 1024;
    for (i = 0; i < n; i++) {
        DWORD len;
        if (IsDone(mods[i])) continue;
        len = GetModuleFileNameW(mods[i], path, MAX_PATH);
        if (len && !IsSystemPath(path, len)) PatchModule(mods[i]);
        SetDone(mods[i], TRUE);
    }
}

/* ntdll DLL-load notification: patch modules as soon as they are mapped and snapped */
typedef struct { USHORT Length, MaximumLength; PWSTR Buffer; } UNICODE_STR;
typedef struct {
    ULONG Flags;
    const UNICODE_STR *FullDllName;
    const UNICODE_STR *BaseDllName;
    PVOID DllBase;
    ULONG SizeOfImage;
} LDR_DLL_LOADED_DATA;
typedef VOID (CALLBACK *LDR_DLL_NOTIFY)(ULONG reason, const LDR_DLL_LOADED_DATA *data, PVOID ctx);
typedef LONG (NTAPI *LdrRegisterDllNotification_t)(ULONG flags, LDR_DLL_NOTIFY cb, PVOID ctx, PVOID *cookie);

static VOID CALLBACK OnDllNotification(ULONG reason, const LDR_DLL_LOADED_DATA *data, PVOID ctx)
{
    (void)ctx;
    if (!data) return;
    if (reason == 2 /* LDR_DLL_NOTIFICATION_REASON_UNLOADED */) { SetDone((HMODULE)data->DllBase, FALSE); return; }
    if (reason != 1 /* LDR_DLL_NOTIFICATION_REASON_LOADED */ || !data->FullDllName) return;
    if (IsSystemPath(data->FullDllName->Buffer, data->FullDllName->Length / sizeof(wchar_t))) return;
    PatchModule((HMODULE)data->DllBase);
}

/* --------------------------------------------------------------- DllMain */

static int EnvFlag(const wchar_t *name, const wchar_t *value)
{
    wchar_t buf[32];
    DWORD n = GetEnvironmentVariableW(name, buf, 32);
    return n && n < 32 && _wcsicmp(buf, value) == 0;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        LdrRegisterDllNotification_t reg;
        PVOID cookie;
        wchar_t exe[MAX_PATH];
        UINT n;

        g_self = inst;
        DisableThreadLibraryCalls(inst);
        InitializeCriticalSection(&g_logLock);
        InitializeCriticalSection(&g_patchLock);
        InitializeCriticalSection(&g_handleLock);
        GetModuleFileNameW(inst, g_selfPath, MAX_PATH);
        n = GetSystemDirectoryW(g_sysDir, MAX_PATH - 2);
        if (n && g_sysDir[n - 1] != L'\\') { g_sysDir[n++] = L'\\'; g_sysDir[n] = 0; }
        g_sysDirLen = n;
        g_trace = EnvFlag(L"XPCWD_MODE", L"trace");
        g_verbose = EnvFlag(L"XPCWD_VERBOSE", L"1");
        g_simNoJungo = !g_trace && EnvFlag(L"XPCWD_SIMULATE_NO_JUNGO", L"1");
        OpenLog();
        GetModuleFileNameW(NULL, exe, MAX_PATH);
        if (GetModuleFileNameA(NULL, g_iseBinA, MAX_PATH)) {
            char *slash = strrchr(g_iseBinA, '\\');
            if (slash) slash[1] = 0; else g_iseBinA[0] = 0;
        }
        Log("xpcwd64 loaded into %ls (%s mode%s)", exe, g_trace ? "TRACE / pass-through" : "WinUSB emulation",
            g_simNoJungo ? ", simulating removed Jungo drivers" : "");
        if (!ResolveHooks()) return TRUE; /* stay loaded but inert */
        if (!g_trace) Emu_ProcessAttach();
        reg = (LdrRegisterDllNotification_t)GetProcAddress(GetModuleHandleA("ntdll.dll"), "LdrRegisterDllNotification");
        if (!reg || reg(0, OnDllNotification, NULL, &cookie) != 0) Log("LdrRegisterDllNotification unavailable");
        PatchAllModules();
    }
    return TRUE;
}
