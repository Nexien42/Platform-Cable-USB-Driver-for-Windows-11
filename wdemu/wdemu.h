/*
 * wdemu.h - shared declarations for the user-mode WinDriver (WINDRVR6) emulator.
 *
 * xpcwd64.dll is loaded into iMPACT (and its child processes) by xpcwd-run.exe.
 * It intercepts the Win32 calls ISE's statically linked WinDriver 10.21 client
 * library makes to the Jungo kernel driver (CreateFileA("\\.\WINDRVR6"),
 * DeviceIoControl, CloseHandle) and either
 *   - emulates them on top of WinUSB (default), or
 *   - passes them through to the real driver and logs everything (XPCWD_MODE=trace).
 */
#pragma once
#define WIN32_LEAN_AND_MEAN
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <windows.h>

/* logging (hook.c) */
extern int g_trace;     /* 1 = pass through to the real windrvr6.sys and log */
extern int g_verbose;   /* 1 = log every emulated ioctl */
void Log(const char *fmt, ...);
void LogHex(const char *label, const void *p, size_t n);

/* hooks forward to these when the handle is an emulated WINDRVR6 handle (wdemu.c) */
void  Emu_ProcessAttach(void);
BOOL  Emu_IsAvailable(void);
void  Emu_OnOpen(HANDLE h);
void  Emu_OnClose(HANDLE h);
DWORD Emu_Ioctl(HANDLE h, DWORD code, void *in, DWORD inSize, void *out, DWORD outSize, DWORD *bytesReturned);

/* injection (inject.c): queue LoadLibraryW(dllPath) as an APC on a suspended thread */
BOOL InjectDll(HANDLE hProcess, HANDLE hThread, const wchar_t *dllPath, const char **why);
