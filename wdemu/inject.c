/*
 * inject.c - load a DLL into a freshly created, still suspended process.
 *
 * The DLL path is written into the child and LoadLibraryW is queued as a user APC
 * on its initial thread. When the thread is resumed it runs the loader's process
 * initialisation (kernel32 etc.), then drains its APC queue before the program's
 * entry point, so the DLL is in place before any of the program's own code runs.
 * kernel32 is mapped at the same address in every process of the same bitness,
 * so our own LoadLibraryW address is valid in the child.
 */
#include "wdemu.h"
#include <wchar.h>

BOOL InjectDll(HANDLE hProcess, HANDLE hThread, const wchar_t *dllPath, const char **why)
{
    BOOL wow = FALSE;
    SIZE_T bytes;
    void *remote;
    PAPCFUNC loadLibraryW;

    *why = NULL;
    if (IsWow64Process(hProcess, &wow) && wow) {
        *why = "child is a 32-bit process (only 64-bit ISE is supported)";
        return FALSE;
    }
    bytes = (wcslen(dllPath) + 1) * sizeof(wchar_t);
    remote = VirtualAllocEx(hProcess, NULL, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote) { *why = "VirtualAllocEx failed"; return FALSE; }
    if (!WriteProcessMemory(hProcess, remote, dllPath, bytes, NULL)) {
        *why = "WriteProcessMemory failed";
        return FALSE;
    }
    loadLibraryW = (PAPCFUNC)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW");
    if (!loadLibraryW || !QueueUserAPC(loadLibraryW, hThread, (ULONG_PTR)remote)) {
        *why = "QueueUserAPC failed";
        return FALSE;
    }
    return TRUE;
}
