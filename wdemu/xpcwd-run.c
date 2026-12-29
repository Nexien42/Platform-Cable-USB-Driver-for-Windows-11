/*
 * xpcwd-run.exe - start a Xilinx ISE program (iMPACT by default) with xpcwd64.dll loaded,
 * so its Platform Cable USB access goes through WinUSB instead of the Jungo WinDriver
 * kernel driver (which Memory Integrity / HVCI blocks).
 *
 *   xpcwd-run.exe [--trace] [--verbose] [program [arguments...]]
 *
 *   (no program)  runs %XILINX%\bin\nt64\impact.exe, or C:\Xilinx\14.7\ISE_DS\ISE\bin\nt64\impact.exe
 *   --trace       pass everything through to the real windrvr6.sys and log it (diagnostics)
 *   --verbose     log every emulated WinDriver call
 *
 * The program's arguments are passed on exactly as given, and the program's exit code is
 * returned. xpcwd64.dll must be in the same folder as this launcher. The log goes to
 * %LOCALAPPDATA%\XilinxFwLoader\wdemu.log (override with XPCWD_LOG).
 *
 * xpcwd-runw.exe is the same program built without a console (for the iMPACT GUI,
 * _impact4.exe); it reports errors in a message box.
 */
#include "wdemu.h"
#include <stdio.h>
#include <wchar.h>

static const wchar_t *SkipWs(const wchar_t *p)
{
    while (*p == L' ' || *p == L'\t') p++;
    return p;
}

/* skip the program name (argv[0] rules: a quoted name ends at the next quote, no escapes) */
static const wchar_t *SkipArg0(const wchar_t *p)
{
    BOOL quoted = FALSE;
    while (*p && (quoted || (*p != L' ' && *p != L'\t'))) {
        if (*p == L'"') quoted = !quoted;
        p++;
    }
    return p;
}

static BOOL IsOpt(const wchar_t *p, const wchar_t *opt)
{
    size_t n = wcslen(opt);
    return _wcsnicmp(p, opt, n) == 0 && (p[n] == 0 || p[n] == L' ' || p[n] == L'\t');
}

#ifdef XPCWD_GUI
/* xpcwd-runw.exe: the same launcher without a console, for GUI programs (_impact4.exe) */
static void Fail(const wchar_t *msg, DWORD err)
{
    wchar_t text[600];
    if (err) _snwprintf(text, 600, L"%s\n\n(Windows error %lu)", msg, err);
    else _snwprintf(text, 600, L"%s", msg);
    text[599] = 0;
    MessageBoxW(NULL, text, L"iMPACT over WinUSB (xpcwd-runw)", MB_OK | MB_ICONERROR);
}
#define Warn(msg) ((void)0) /* nothing to show it on; it is in the log */
#else
static void Fail(const wchar_t *msg, DWORD err)
{
    fwprintf(stderr, L"xpcwd-run: %ls", msg);
    if (err) fwprintf(stderr, L" (error %lu)", err);
    fwprintf(stderr, L"\n");
}
#define Warn(msg) fwprintf(stderr, L"xpcwd-run: %ls\n", msg)
#endif

int wmain(void)
{
    const wchar_t *p = SkipWs(SkipArg0(GetCommandLineW()));
    wchar_t dll[MAX_PATH], *slash, *cmd;
    size_t cmdLen;
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    DWORD code = 1;
    const char *why;

    for (;;) {
        if (IsOpt(p, L"--trace")) { SetEnvironmentVariableW(L"XPCWD_MODE", L"trace"); p = SkipWs(p + 7); }
        else if (IsOpt(p, L"--verbose")) { SetEnvironmentVariableW(L"XPCWD_VERBOSE", L"1"); p = SkipWs(p + 9); }
        else if (IsOpt(p, L"--help") || IsOpt(p, L"-h") || IsOpt(p, L"/?")) {
            wprintf(L"usage: xpcwd-run.exe [--trace] [--verbose] [program [arguments...]]\n"
                    L"Starts the program (default: ISE 64-bit iMPACT) with Platform Cable USB access\n"
                    L"redirected from the Jungo WinDriver kernel driver to WinUSB.\n");
            return 0;
        }
        else break;
    }

    if (*p) {
        cmdLen = wcslen(p) + 1;
        cmd = (wchar_t *)HeapAlloc(GetProcessHeap(), 0, cmdLen * sizeof(wchar_t));
        if (!cmd) return 1;
        wcscpy(cmd, p);
    } else {
        wchar_t xil[MAX_PATH], exe[MAX_PATH];
        DWORD n = GetEnvironmentVariableW(L"XILINX", xil, MAX_PATH);
        if (n && n < MAX_PATH - 40) _snwprintf(exe, MAX_PATH, L"%s\\bin\\nt64\\impact.exe", xil);
        else wcscpy(exe, L"C:\\Xilinx\\14.7\\ISE_DS\\ISE\\bin\\nt64\\impact.exe");
        if (GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES) {
            Fail(L"iMPACT not found; give the program to run on the command line", 0);
            return 1;
        }
        cmdLen = wcslen(exe) + 3;
        cmd = (wchar_t *)HeapAlloc(GetProcessHeap(), 0, cmdLen * sizeof(wchar_t));
        if (!cmd) return 1;
        _snwprintf(cmd, cmdLen, L"\"%s\"", exe);
    }

    GetModuleFileNameW(NULL, dll, MAX_PATH);
    slash = wcsrchr(dll, L'\\');
    if (!slash || slash - dll > MAX_PATH - 16) return 1;
    wcscpy(slash + 1, L"xpcwd64.dll");
    if (GetFileAttributesW(dll) == INVALID_FILE_ATTRIBUTES) {
        Fail(L"xpcwd64.dll is missing next to xpcwd-run.exe", 0);
        return 1;
    }

    ZeroMemory(&si, sizeof si);
    si.cb = sizeof si;
    /* The program is always created as a debuggee and detached again before it runs a single
       instruction (detaching also clears the PEB's BeingDebugged flag, so it starts exactly
       as normal). Creating a debuggee is the documented way past an Image File Execution
       Options "Debugger" redirection, which install-impact.ps1 sets up for _impact.exe and
       _impact4.exe so that every start of iMPACT comes through this launcher; doing it
       unconditionally means the launcher can never end up starting itself again. */
    if (!CreateProcessW(NULL, cmd, NULL, NULL, TRUE, CREATE_SUSPENDED | DEBUG_ONLY_THIS_PROCESS, NULL, NULL, &si, &pi)) {
        /* An IFEO redirection passes on the caller's command line, whose program name may
           be bare (the caller gave the full path separately): look in ISE's bin\nt64 too. */
        DWORD err = GetLastError();
        wchar_t name[MAX_PATH], xil[MAX_PATH], app[MAX_PATH], *e;
        const wchar_t *q = cmd;
        size_t n = 0;
        DWORD xn = GetEnvironmentVariableW(L"XILINX", xil, MAX_PATH);
        BOOL ok = FALSE;
        if (*q == L'"') q++;
        while (*q && *q != L'"' && *q != L' ' && *q != L'\t' && n < MAX_PATH - 5) name[n++] = *q++;
        name[n] = 0;
        e = wcsrchr(name, L'.');
        if (!e || _wcsicmp(e, L".exe") != 0) wcscat(name, L".exe");
        if ((err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) && !wcschr(name, L'\\') &&
            !wcschr(name, L'/') && xn && xn + n + 16 < MAX_PATH) {
            while (xn > 3 && xil[xn - 1] == L'\\') xil[--xn] = 0;
            _snwprintf(app, MAX_PATH, L"%s\\bin\\nt64\\%s", xil, name);
            ok = CreateProcessW(app, cmd, NULL, NULL, TRUE, CREATE_SUSPENDED | DEBUG_ONLY_THIS_PROCESS, NULL, NULL, &si, &pi);
        }
        if (!ok) {
            Fail(L"cannot start the program", err);
            return 1;
        }
    }
    DebugSetProcessKillOnExit(FALSE);
    if (!DebugActiveProcessStop(pi.dwProcessId)) {
        Fail(L"cannot detach from the program", GetLastError());
        TerminateProcess(pi.hProcess, 1);
        return 1;
    }
    if (!InjectDll(pi.hProcess, pi.hThread, dll, &why)) {
        /* e.g. 32-bit iMPACT: run it as it is (it then needs the Jungo driver) */
        wchar_t msg[200];
        _snwprintf(msg, 200, L"running the program without the WinUSB redirection: %hs", why);
        msg[199] = 0;
        Warn(msg);
    }
#ifndef XPCWD_GUI
    /* Ctrl+C reaches the program too; keep waiting so its exit code is returned */
    SetConsoleCtrlHandler(NULL, TRUE);
#endif
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    WaitForSingleObject(pi.hProcess, INFINITE);
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    return (int)code;
}
