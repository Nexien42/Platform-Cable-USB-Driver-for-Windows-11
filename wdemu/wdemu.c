/*
 * wdemu.c - WinDriver 10.21 (windrvr6.sys) emulation on top of WinUSB, for the Xilinx
 * Platform Cable USB (03FD:0008) bound to WinUSB by driver\xpc_winusb.inf.
 *
 * ISE 14.7 links Jungo's WinDriver client library statically. It talks to the kernel
 * driver with DeviceIoControl(METHOD_NEITHER) on "\\.\WINDRVR6": the input buffer is the
 * WinDriver structure itself (updated in place) and the 4-byte output buffer receives
 * the WinDriver status code; DeviceIoControl's own return value is ignored.
 *
 * The ioctl numbers, structure sizes and field offsets below were taken from a trace of
 * iMPACT talking to the real windrvr6.sys 10.21 (x64) and from the call sites in
 * libUsbUtilities.dll. Only what iMPACT's USB cable code uses is implemented; ISA/PCI
 * card access (used for parallel-port cables) is refused, which iMPACT reports as
 * "Cable connection failed" for LPT ports, exactly as on a PC without parallel ports.
 *
 * Plug and play: EVENT_REGISTER + INT_ENABLE/INT_WAIT/EVENT_PULL is WinDriver's hot-plug
 * mechanism. Matching cables present at registration are reported as WD_INSERT events;
 * later arrivals and removals come from a CM_Register_Notification watch.
 *
 * Firmware: the cable runs the stage-1 firmware loaded by XilinxFwLoader (from
 * xusb_xlp.sys), which cannot do JTAG. When a cable is opened and its firmware version is
 * not the one of ISE's own %XILINX%\data\xusb_xlp.hex, that image is loaded into it first
 * (FX2 0xA0 RAM load into the running device, twice, followed by SET_INTERFACE to arm the
 * bulk endpoints; see LoadIseFirmware), which is what iMPACT would otherwise try to do
 * itself.
 */
#include "wdemu.h"
#include <setupapi.h>
#include <winusb.h>
#include <cfgmgr32.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

/* ---------------------------------------------------------------- WinDriver ABI */

enum {
    FN_VERSION = 0xD10, FN_INT_DISABLE = 0xD1F, FN_SLEEP = 0xD27, FN_CARD_UNREGISTER = 0xD2B,
    FN_INT_WAIT = 0xD4B, FN_LICENSE = 0xD52, FN_DEBUG_ADD = 0xD64,
    FN_USB_SET_INTERFACE = 0xD81, FN_USB_RESET_PIPE = 0xD82, FN_USB_TRANSFER = 0xD83,
    FN_USB_HALT_TRANSFER = 0xD85, FN_EVENT_UNREGISTER = 0xD87, FN_EVENT_PULL = 0xD88,
    FN_EVENT_SEND = 0xD89, FN_USB_WAKEUP = 0xD8A, FN_USB_RESET_DEVICE = 0xD8B,
    FN_TRANSFER = 0xD8C, FN_MULTI_TRANSFER = 0xD8D, FN_INT_ENABLE = 0xD8E,
    FN_GET_DEVICE_PROPERTY = 0xD90, FN_CARD_REGISTER = 0xDA4, FN_EVENT_REGISTER = 0xDA5,
    FN_USB_GET_DEVICE_DATA = 0xDA7,
};
#define WD_IOCTL_TYPE 0x9538u

#define WD_STATUS_SUCCESS         0x00000000u
#define WD_INVALID_HANDLE         0x20000001u
#define WD_INVALID_PIPE_NUMBER    0x20000002u
#define WD_INSUFFICIENT_RESOURCES 0x20000005u
#define WD_SYSTEM_INTERNAL_ERROR  0x20000007u
#define WD_NOT_IMPLEMENTED        0x2000000Au
#define WD_DEVICE_NOT_FOUND       0x2000000Fu
#define WD_WRONG_UNIQUE_ID        0x20000010u
#define WD_TIME_OUT_EXPIRED       0x20000015u
#define WD_IRP_CANCELED           0x20000016u
#define WD_INVALID_PARAMETER      0x2000001Bu
#define WD_INVALID_IOCTL          0x2000001Fu
#define WD_OPERATION_FAILED       0x20000020u
#define WD_USBD_STATUS_STALL_PID     0xC0000004u

#define WD_BUS_USB  0xFFFFFFFEu
#define WD_INSERT   1u
#define WD_REMOVE   2u

typedef struct { DWORD dwVer; char cVer[128]; } WD_VERSION;
typedef struct { char cLicense[128]; DWORD dwLicense; DWORD dwLicense2; } WD_LICENSE;

typedef struct {
    WORD VendorId, ProductId;
    BYTE bDeviceClass, bDeviceSubClass, bInterfaceClass, bInterfaceSubClass, bInterfaceProtocol;
} WDU_MATCH_TABLE;

typedef struct {
    DWORD hEvent;           /* 0x00 */
    DWORD dwAction;         /* 0x04 WD_INSERT, WD_REMOVE, power events */
    DWORD dwStatus;         /* 0x08 */
    DWORD dwEventId;        /* 0x0C */
    DWORD dwCardType;       /* 0x10 WD_BUS_USB */
    DWORD hKernelPlugIn;    /* 0x14 */
    DWORD dwOptions;        /* 0x18 bit 0 = WD_ACKNOWLEDGE (library then replies with EVENT_SEND) */
    DWORD dwVendorId;       /* 0x1C u.Usb.deviceId */
    DWORD dwProductId;      /* 0x20 */
    DWORD dwUniqueID;       /* 0x24 u.Usb.dwUniqueID */
    DWORD dwUnionPad[2];    /* 0x28 rest of the union (PCI slot) */
    DWORD dwEventVer;       /* 0x30 */
    DWORD dwNumMatchTables; /* 0x34 */
    WDU_MATCH_TABLE matchTables[1]; /* 0x38 */
} WD_EVENT;

typedef struct { DWORD hKernelPlugIn, dwMessage; PVOID pData; DWORD dwResult; } WD_KERNEL_PLUGIN_CALL;

typedef struct {
    DWORD hInterrupt;       /* 0x00 = WD_EVENT.hEvent for the hot-plug wait */
    DWORD dwOptions;        /* 0x04 */
    PVOID Cmd;              /* 0x08 */
    DWORD dwCmds;           /* 0x10 */
    WD_KERNEL_PLUGIN_CALL kpCall; /* 0x18 */
    DWORD fEnableOk;        /* 0x30 */
    DWORD dwCounter;        /* 0x34 */
    DWORD dwLost;           /* 0x38 */
    DWORD fStopped;         /* 0x3C 0 = event pending, 1 = disabled, 2 = interrupted (retry) */
} WD_INTERRUPT;

typedef struct { DWORD dwUniqueID; PVOID pBuf; DWORD dwBytes; DWORD dwOptions; } WDU_GET_DEVICE_DATA;
typedef struct { DWORD dwUniqueID, dwInterfaceNum, dwAlternateSetting, dwOptions; } WDU_SET_INTERFACE;
typedef struct { DWORD dwUniqueID, dwPipeNum, dwOptions; } WDU_RESET_PIPE;  /* also HALT_TRANSFER */
typedef struct { DWORD dwUniqueID, dwOptions; } WDU_WAKEUP;                 /* also RESET_DEVICE */
typedef struct {
    DWORD dwUniqueID, dwPipeNum, fRead, dwOptions;
    PVOID pBuffer;
    DWORD dwBufferSize, dwBytesTransferred;
    UCHAR SetupPacket[8];
    DWORD dwTimeout;        /* ms, 0 = infinite */
} WDU_TRANSFER;
typedef struct { DWORD dwMicroSeconds, dwOptions; } WD_SLEEP;

/* the device information tree returned by GET_DEVICE_DATA */
typedef struct {
    UCHAR bLength, bDescriptorType; USHORT bcdUSB;
    UCHAR bDeviceClass, bDeviceSubClass, bDeviceProtocol, bMaxPacketSize0;
    USHORT idVendor, idProduct, bcdDevice;
    UCHAR iManufacturer, iProduct, iSerialNumber, bNumConfigurations;
} WDU_DEVICE_DESCRIPTOR;
typedef struct {
    UCHAR bLength, bDescriptorType; USHORT wTotalLength;
    UCHAR bNumInterfaces, bConfigurationValue, iConfiguration, bmAttributes, MaxPower;
} WDU_CONFIGURATION_DESCRIPTOR;
typedef struct {
    UCHAR bLength, bDescriptorType, bInterfaceNumber, bAlternateSetting, bNumEndpoints;
    UCHAR bInterfaceClass, bInterfaceSubClass, bInterfaceProtocol, iInterface;
} WDU_INTERFACE_DESCRIPTOR;
typedef struct {
    UCHAR bLength, bDescriptorType, bEndpointAddress, bmAttributes; USHORT wMaxPacketSize; UCHAR bInterval;
} WDU_ENDPOINT_DESCRIPTOR;
typedef struct { DWORD dwNumber, dwMaximumPacketSize, type, direction, dwInterval; } WDU_PIPE_INFO;
typedef struct {
    WDU_INTERFACE_DESCRIPTOR Descriptor;
    WDU_ENDPOINT_DESCRIPTOR *pEndpointDescriptors;
    WDU_PIPE_INFO *pPipes;
} WDU_ALTERNATE_SETTING;
typedef struct {
    WDU_ALTERNATE_SETTING *pAlternateSettings;
    DWORD dwNumAltSettings;
    WDU_ALTERNATE_SETTING *pActiveAltSetting;
} WDU_INTERFACE;
typedef struct {
    WDU_CONFIGURATION_DESCRIPTOR Descriptor;
    DWORD dwNumInterfaces;
    WDU_INTERFACE *pInterfaces;
} WDU_CONFIGURATION;
#define WD_USB_MAX_INTERFACES 30
typedef struct {
    WDU_DEVICE_DESCRIPTOR Descriptor;
    WDU_PIPE_INFO Pipe0;
    WDU_CONFIGURATION *pConfigs;
    WDU_CONFIGURATION *pActiveConfig;
    WDU_INTERFACE *pActiveInterface[WD_USB_MAX_INTERFACES];
} WDU_DEVICE;

enum { PIPE_TYPE_CONTROL = 0, PIPE_TYPE_ISOCHRONOUS = 1, PIPE_TYPE_BULK = 2, PIPE_TYPE_INTERRUPT = 3 };
enum { WDU_DIR_IN = 1, WDU_DIR_OUT = 2, WDU_DIR_IN_OUT = 3 };

/* layout checks against the sizes the library passes and the offsets it reads */
C_ASSERT(sizeof(WD_VERSION) == 132);
C_ASSERT(sizeof(WD_LICENSE) == 136);
C_ASSERT(sizeof(WD_EVENT) == 0x44);
C_ASSERT(FIELD_OFFSET(WD_EVENT, dwUniqueID) == 0x24);
C_ASSERT(FIELD_OFFSET(WD_EVENT, matchTables) == 0x38);
C_ASSERT(sizeof(WD_INTERRUPT) == 64);
C_ASSERT(FIELD_OFFSET(WD_INTERRUPT, fStopped) == 0x3C);
C_ASSERT(sizeof(WDU_GET_DEVICE_DATA) == 0x18);
C_ASSERT(sizeof(WDU_SET_INTERFACE) == 16);
C_ASSERT(sizeof(WDU_RESET_PIPE) == 12);
C_ASSERT(sizeof(WDU_WAKEUP) == 8);
C_ASSERT(sizeof(WDU_TRANSFER) == 0x30);
C_ASSERT(FIELD_OFFSET(WDU_TRANSFER, dwBytesTransferred) == 0x1C);
C_ASSERT(FIELD_OFFSET(WDU_TRANSFER, dwTimeout) == 0x28);
C_ASSERT(sizeof(WDU_DEVICE_DESCRIPTOR) == 18);
C_ASSERT(FIELD_OFFSET(WDU_DEVICE, pActiveInterface) == 0x38);
C_ASSERT(FIELD_OFFSET(WDU_INTERFACE, pActiveAltSetting) == 0x10);

/* ------------------------------------------------------------------- devices */

/* {FD93A9C5-2B97-49F6-A94A-A388AABFA084}: 03FD:0008 on WinUSB (xpc_winusb.inf) */
static const GUID XPC_GUID = { 0xFD93A9C5, 0x2B97, 0x49F6, { 0xA9, 0x4A, 0xA3, 0x88, 0xAA, 0xBF, 0xA0, 0x84 } };
/* {DDFF0F20-B888-4DDA-8DD1-14D479CAE4CA}: 03FD:000F (no firmware yet) on WinUSB (xlp_winusb.inf) */
static const GUID XLP_GUID = { 0xDDFF0F20, 0xB888, 0x4DDA, { 0x8D, 0xD1, 0x14, 0xD4, 0x79, 0xCA, 0xE4, 0xCA } };

#define MAX_PIPES 32
typedef struct DEV {
    struct DEV *next;
    wchar_t path[512];
    DWORD uid;
    BOOL present;                 /* interface currently exists */
    BOOL seen;                    /* found by the current scan */
    BOOL openFailLogged;
    SRWLOCK io;                   /* shared: transfers; exclusive: open/close */
    HANDLE file;
    WINUSB_INTERFACE_HANDLE usb;  /* NULL = not open */
    WORD vid, pid;
    BYTE devDesc[18];
    BYTE *cfgDesc;
    USHORT cfgLen;
    ULONG timeout[MAX_PIPES];     /* PIPE_TRANSFER_TIMEOUT currently set, ~0 = unknown */
    BOOL cpucsHeld;               /* iMPACT holds the FX2 CPU in reset (firmware download) */
} DEV;

#define MAX_TABLES 16
#define MAX_QUEUE 32
#define MAX_SEEN 16
typedef struct EVT {
    struct EVT *next;
    DWORD handle;
    HANDLE owner;                 /* WINDRVR6 handle it was registered on */
    DWORD actionMask, options, nTables;
    WDU_MATCH_TABLE tables[MAX_TABLES];
    BOOL enabled, stopped;
    DWORD counter;
    struct { DWORD action, uid; WORD vid, pid; WDU_MATCH_TABLE table; } q[MAX_QUEUE];
    int qHead, qCount;
    DWORD seen[MAX_SEEN];         /* devices reported as inserted */
} EVT;

static CRITICAL_SECTION g_lock;
static CONDITION_VARIABLE g_cv;
static DEV *g_devs;
static EVT *g_evts;
static DWORD g_nextUid = 0x100, g_nextEvt = 1, g_nextEventId = 1;
static HANDLE g_hotplugThread, g_hotplugWake;
static HCMNOTIFICATION g_cmNotify;
static volatile LONG g_inited;

static DWORD MapWinUsbError(DWORD err)
{
    switch (err) {
    case ERROR_SUCCESS: return WD_STATUS_SUCCESS;
    case ERROR_SEM_TIMEOUT: return WD_TIME_OUT_EXPIRED;
    case ERROR_OPERATION_ABORTED: return WD_IRP_CANCELED;
    case ERROR_GEN_FAILURE: return WD_USBD_STATUS_STALL_PID;
    case ERROR_INVALID_PARAMETER: return WD_INVALID_PARAMETER;
    case ERROR_NOT_ENOUGH_MEMORY: case ERROR_NO_SYSTEM_RESOURCES: return WD_INSUFFICIENT_RESOURCES;
    case ERROR_BAD_COMMAND: case ERROR_DEVICE_NOT_CONNECTED: case ERROR_NO_SUCH_DEVICE:
    case ERROR_FILE_NOT_FOUND: case ERROR_INVALID_HANDLE: case ERROR_NOT_READY:
        return WD_DEVICE_NOT_FOUND;
    default: return WD_OPERATION_FAILED;
    }
}

static int PipeIndex(BYTE ep) { return (ep & 0x0F) | ((ep & 0x80) ? 16 : 0); }

static void SetPipeTimeout(DEV *d, BYTE ep, ULONG ms)
{
    int i = PipeIndex(ep);
    if (d->timeout[i] == ms) return;
    if (WinUsb_SetPipePolicy(d->usb, ep, PIPE_TRANSFER_TIMEOUT, sizeof ms, &ms)) d->timeout[i] = ms;
}

static void ForgetPipeTimeouts(DEV *d)
{
    int i;
    for (i = 0; i < MAX_PIPES; i++) d->timeout[i] = ~0u;
}

static BOOL Control(DEV *d, BYTE type, BYTE req, WORD value, WORD index, void *buf, WORD len, ULONG *done, ULONG ms)
{
    WINUSB_SETUP_PACKET sp;
    ULONG n = 0;
    BOOL ok;
    sp.RequestType = type; sp.Request = req; sp.Value = value; sp.Index = index; sp.Length = len;
    SetPipeTimeout(d, 0, ms);
    ok = WinUsb_ControlTransfer(d->usb, sp, (PUCHAR)buf, len, &n, NULL);
    if (done) *done = n;
    return ok;
}

/* ---------------------------------------------------------------- firmware */

static BOOL FindIseHex(wchar_t *path)
{
    wchar_t xil[MAX_PATH], *p;
    DWORD n = GetEnvironmentVariableW(L"XPCWD_FIRMWARE", path, MAX_PATH);
    if (n && n < MAX_PATH) return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
    n = GetEnvironmentVariableW(L"XILINX", xil, MAX_PATH);
    if (n && n < MAX_PATH - 32) {
        while (n > 3 && (xil[n - 1] == L'\\' || xil[n - 1] == L'/')) xil[--n] = 0;
        _snwprintf(path, MAX_PATH, L"%s\\data\\xusb_xlp.hex", xil);
        if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES) return TRUE;
    }
    /* <ISE>\bin\nt64\_impact.exe -> <ISE>\data\xusb_xlp.hex */
    if (!GetModuleFileNameW(NULL, xil, MAX_PATH)) return FALSE;
    for (n = 0; n < 3; n++) {
        p = wcsrchr(xil, L'\\');
        if (!p) return FALSE;
        *p = 0;
    }
    _snwprintf(path, MAX_PATH, L"%s\\data\\xusb_xlp.hex", xil);
    return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

static int HexNibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

/* Intel HEX -> 64 KB image + per-byte "used" map; returns number of data bytes or -1 */
static int ParseHex(const wchar_t *path, BYTE *image, BYTE *used)
{
    FILE *f = _wfopen(path, L"rt");
    char line[600];
    int total = 0;
    if (!f) return -1;
    while (fgets(line, sizeof line, f)) {
        BYTE rec[300];
        int i, n = 0, sum = 0, len, addr, type;
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        if (*s != ':') continue;
        for (s++; HexNibble(s[0]) >= 0 && HexNibble(s[1]) >= 0 && n < (int)sizeof rec; s += 2)
            rec[n++] = (BYTE)(HexNibble(s[0]) << 4 | HexNibble(s[1]));
        if (n < 5) { fclose(f); return -1; }
        for (i = 0; i < n; i++) sum += rec[i];
        len = rec[0]; addr = rec[1] << 8 | rec[2]; type = rec[3];
        if ((sum & 0xFF) != 0 || n != len + 5) { fclose(f); return -1; }
        if (type == 1) break;
        if (type != 0) continue;
        for (i = 0; i < len && addr + i < 0x10000; i++) {
            image[addr + i] = rec[4 + i];
            used[addr + i] = 1;
            total++;
        }
    }
    fclose(f);
    return total;
}

#define CPUCS 0xE600
static BOOL Fx2Write(DEV *d, WORD addr, const BYTE *data, WORD len)
{
    ULONG done = 0;
    return Control(d, 0x40, 0xA0, addr, 0, (void *)data, len, &done, 2000) && done == len;
}

static BOOL ReadVersions(DEV *d, WORD *fw, WORD *cpld)
{
    BYTE b[2];
    ULONG n = 0;
    *fw = *cpld = 0;
    if (!Control(d, 0xC0, 0xB0, 0x50, 0, b, 2, &n, 1000) || n != 2) return FALSE;
    *fw = (WORD)(b[0] | b[1] << 8);
    if (!Control(d, 0xC0, 0xB0, 0x50, 1, b, 2, &n, 1000) || n != 2) return FALSE;
    *cpld = (WORD)(b[0] | b[1] << 8);
    return TRUE;
}

/* Load ISE's xusb_xlp.hex into the running cable through the FX2's built-in 0xA0 request.
 *
 * Measured on this cable (DLC9LP): when the operational firmware is started on top of the
 * stage-1 firmware, its bulk OUT endpoint EP2 never accepts data, even after SET_INTERFACE
 * or SET_CONFIGURATION. Started a second time (on top of itself) it works. So the image is
 * loaded twice, ~300 ms apart. The firmware also starts without a bus reset or
 * re-enumeration, so the host never sends SET_INTERFACE on its own; we do, which makes the
 * firmware arm its bulk endpoints (WinUSB then also resets its pipe policies). */
static BOOL LoadIseFirmware(DEV *d, int passes, const char *why)
{
    wchar_t hex[MAX_PATH];
    BYTE *image, *used;
    BYTE one = 1, zero = 0;
    int bytes, a, pass;
    BOOL ok = TRUE;

    if (!FindIseHex(hex)) {
        Log("  ISE's data\\xusb_xlp.hex was not found (set XILINX or XPCWD_FIRMWARE)");
        return FALSE;
    }
    image = (BYTE *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, 0x20000);
    if (!image) return FALSE;
    used = image + 0x10000;
    bytes = ParseHex(hex, image, used);
    if (bytes <= 0) {
        Log("  cannot parse %ls", hex);
        HeapFree(GetProcessHeap(), 0, image);
        return FALSE;
    }
    Log("  %s: loading %ls (%d bytes, %d pass%s)", why, hex, bytes, passes, passes == 1 ? "" : "es");
    for (pass = 0; ok && pass < passes; pass++) {
        ok = Fx2Write(d, CPUCS, &one, 1);
        for (a = 0; ok && a < 0x10000;) {
            int start;
            if (!used[a] || a == CPUCS) { a++; continue; }
            start = a;
            while (a < 0x10000 && used[a] && a != CPUCS && a - start < 256) a++;
            ok = Fx2Write(d, (WORD)start, image + start, (WORD)(a - start));
        }
        if (ok) ok = Fx2Write(d, CPUCS, &zero, 1);
        Sleep(300);
    }
    HeapFree(GetProcessHeap(), 0, image);
    if (!ok) {
        Log("  firmware load failed (error %lu)", GetLastError());
        return FALSE;
    }
    if (!WinUsb_SetCurrentAlternateSetting(d->usb, 0))
        Log("  SET_INTERFACE after the firmware start failed (error %lu)", GetLastError());
    ForgetPipeTimeouts(d);
    WinUsb_FlushPipe(d->usb, 0x86);
    return TRUE;
}

/* The version ISE's xusb_xlp.hex reports once running, learned the first time we load it
   and remembered per file (size + date) in HKCU\Software\XilinxFwLoader\wdemu. */
#define WDEMU_KEY L"Software\\XilinxFwLoader\\wdemu"
static BOOL HexStamp(wchar_t *stamp, size_t n)
{
    wchar_t hex[MAX_PATH];
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!FindIseHex(hex) || !GetFileAttributesExW(hex, GetFileExInfoStandard, &fa)) return FALSE;
    /* size + date only: the path is spelled differently depending on how iMPACT was started */
    _snwprintf(stamp, n, L"xusb_xlp.hex|%lu|%08lX%08lX", fa.nFileSizeLow, fa.ftLastWriteTime.dwHighDateTime,
               fa.ftLastWriteTime.dwLowDateTime);
    stamp[n - 1] = 0;
    return TRUE;
}

static BOOL KnownIseVersion(WORD *ver)
{
    wchar_t stamp[400], saved[400];
    DWORD v = 0, cb = sizeof saved, cbv = sizeof v;
    if (!HexStamp(stamp, 400)) return FALSE;
    if (RegGetValueW(HKEY_CURRENT_USER, WDEMU_KEY, L"HexStamp", RRF_RT_REG_SZ, NULL, saved, &cb) != ERROR_SUCCESS ||
        wcscmp(stamp, saved) != 0 ||
        RegGetValueW(HKEY_CURRENT_USER, WDEMU_KEY, L"HexVersion", RRF_RT_REG_DWORD, NULL, &v, &cbv) != ERROR_SUCCESS)
        return FALSE;
    *ver = (WORD)v;
    return TRUE;
}

static void RememberIseVersion(WORD ver)
{
    wchar_t stamp[400];
    DWORD v = ver;
    HKEY k;
    if (!HexStamp(stamp, 400) || RegCreateKeyExW(HKEY_CURRENT_USER, WDEMU_KEY, 0, NULL, 0, KEY_SET_VALUE, NULL, &k, NULL))
        return;
    RegSetValueExW(k, L"HexStamp", 0, REG_SZ, (const BYTE *)stamp, (DWORD)((wcslen(stamp) + 1) * sizeof(wchar_t)));
    RegSetValueExW(k, L"HexVersion", 0, REG_DWORD, (const BYTE *)&v, sizeof v);
    RegCloseKey(k);
}

static void EnsureJtagFirmware(DEV *d)
{
    WORD fw, cpld, want = 0;
    wchar_t tmp[4];
    BOOL answered = ReadVersions(d, &fw, &cpld);
    BOOL known = KnownIseVersion(&want);
    char why[96];

    if (answered && known && fw == want) {
        Log("  cable firmware 0x%04X (ISE's), CPLD 0x%04X", fw, cpld);
        return;
    }
    if (GetEnvironmentVariableW(L"XPCWD_NO_FW_UPGRADE", tmp, 4)) {
        Log("  cable firmware 0x%04X, CPLD 0x%04X (XPCWD_NO_FW_UPGRADE set; leaving it to iMPACT)", fw, cpld);
        return;
    }
    if (!answered) strcpy(why, "cable firmware not answering");
    else if (known) sprintf(why, "cable runs firmware 0x%04X, ISE's is 0x%04X", fw, want);
    else sprintf(why, "cable runs firmware 0x%04X, version of ISE's not known yet", fw);
    if (!LoadIseFirmware(d, 2, why)) return;
    if (ReadVersions(d, &fw, &cpld)) {
        Log("  firmware started: version 0x%04X, CPLD 0x%04X", fw, cpld);
        RememberIseVersion(fw);
    } else {
        Log("  firmware loaded but the cable does not answer (error %lu)", GetLastError());
    }
}

/* ------------------------------------------------------------ open / close */

static void CloseDevLocked(DEV *d)  /* caller holds d->io exclusively */
{
    if (d->usb) { WinUsb_Free(d->usb); d->usb = NULL; }
    if (d->file && d->file != INVALID_HANDLE_VALUE) CloseHandle(d->file);
    d->file = NULL;
}

static BOOL OpenDev(DEV *d)
{
    USB_INTERFACE_DESCRIPTOR ifd;
    BYTE hdr[9];
    ULONG n = 0;
    int i;
    BOOL ok = FALSE;

    AcquireSRWLockExclusive(&d->io);
    if (d->usb) { ReleaseSRWLockExclusive(&d->io); return TRUE; }
    d->file = CreateFileW(d->path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, NULL);
    if (d->file == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        d->file = NULL;
        if (!d->openFailLogged) {
            if (e == ERROR_ACCESS_DENIED)
                Log("cable %lu is in use by another program (an XVC session or another iMPACT?); will retry", d->uid);
            else
                Log("cannot open cable %lu (error %lu); will retry", d->uid, e);
            d->openFailLogged = TRUE;
        }
        ReleaseSRWLockExclusive(&d->io);
        return FALSE;
    }
    d->openFailLogged = FALSE;
    if (!WinUsb_Initialize(d->file, &d->usb)) {
        Log("WinUsb_Initialize failed for cable %lu (error %lu)", d->uid, GetLastError());
        d->usb = NULL;
        goto done;
    }
    ForgetPipeTimeouts(d);
    if (!WinUsb_GetDescriptor(d->usb, USB_DEVICE_DESCRIPTOR_TYPE, 0, 0, d->devDesc, sizeof d->devDesc, &n) || n < 18 ||
        !WinUsb_GetDescriptor(d->usb, USB_CONFIGURATION_DESCRIPTOR_TYPE, 0, 0, hdr, sizeof hdr, &n) || n < 9) {
        Log("cannot read descriptors of cable %lu (error %lu)", d->uid, GetLastError());
        goto done;
    }
    d->cfgLen = (USHORT)(hdr[2] | hdr[3] << 8);
    if (d->cfgDesc) HeapFree(GetProcessHeap(), 0, d->cfgDesc);
    d->cfgDesc = (BYTE *)HeapAlloc(GetProcessHeap(), 0, d->cfgLen);
    if (!d->cfgDesc || !WinUsb_GetDescriptor(d->usb, USB_CONFIGURATION_DESCRIPTOR_TYPE, 0, 0, d->cfgDesc, d->cfgLen, &n) ||
        n != d->cfgLen) {
        Log("cannot read the configuration descriptor of cable %lu (error %lu)", d->uid, GetLastError());
        goto done;
    }
    d->vid = (WORD)(d->devDesc[8] | d->devDesc[9] << 8);
    d->pid = (WORD)(d->devDesc[10] | d->devDesc[11] << 8);
    if (WinUsb_QueryInterfaceSettings(d->usb, 0, &ifd)) {
        for (i = 0; i < ifd.bNumEndpoints; i++) {
            WINUSB_PIPE_INFORMATION pi;
            if (WinUsb_QueryPipe(d->usb, 0, (UCHAR)i, &pi) && (pi.PipeId & 0x80)) WinUsb_FlushPipe(d->usb, pi.PipeId);
        }
    }
    d->cpucsHeld = FALSE;
    Log("opened cable %lu (%04X:%04X) %ls", d->uid, d->vid, d->pid, d->path);
    EnsureJtagFirmware(d);
    ok = TRUE;
done:
    if (!ok) CloseDevLocked(d);
    ReleaseSRWLockExclusive(&d->io);
    return ok;
}

static void CloseDev(DEV *d, const char *why)
{
    if (!d->usb) return;
    /* unblock transfers still waiting in WinUSB before taking the lock exclusively */
    if (d->usb) { WinUsb_AbortPipe(d->usb, 0x86); WinUsb_AbortPipe(d->usb, 0x02); }
    AcquireSRWLockExclusive(&d->io);
    if (d->usb) Log("closing cable %lu (%s)", d->uid, why);
    CloseDevLocked(d);
    ReleaseSRWLockExclusive(&d->io);
}

/* ------------------------------------------------------------ device list */

static DEV *FindDevByUid(DWORD uid)
{
    DEV *d;
    for (d = g_devs; d; d = d->next)
        if (d->uid == uid) return d;
    return NULL;
}

/* Rescan present WinUSB cables; caller holds g_lock. Returns TRUE if anything changed. */
static BOOL ScanDevicesLocked(void)
{
    HDEVINFO set = SetupDiGetClassDevsW(&XPC_GUID, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    SP_DEVICE_INTERFACE_DATA ifd;
    DEV *d;
    DWORD i;
    BOOL changed = FALSE;

    for (d = g_devs; d; d = d->next) d->seen = FALSE;
    if (set != INVALID_HANDLE_VALUE) {
        ifd.cbSize = sizeof ifd;
        for (i = 0; SetupDiEnumDeviceInterfaces(set, NULL, &XPC_GUID, i, &ifd); i++) {
            BYTE buf[sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W) + 1024];
            SP_DEVICE_INTERFACE_DETAIL_DATA_W *det = (SP_DEVICE_INTERFACE_DETAIL_DATA_W *)buf;
            det->cbSize = sizeof *det;
            if (!SetupDiGetDeviceInterfaceDetailW(set, &ifd, det, sizeof buf, NULL, NULL)) continue;
            for (d = g_devs; d; d = d->next)
                if (_wcsicmp(d->path, det->DevicePath) == 0) break;
            if (!d) {
                d = (DEV *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *d);
                if (!d) continue;
                wcsncpy(d->path, det->DevicePath, 511);
                InitializeSRWLock(&d->io);
                d->next = g_devs;
                g_devs = d;
            }
            d->seen = TRUE;
            if (!d->present) {          /* new, or back after an unplug: new unique ID */
                d->uid = g_nextUid++;
                d->present = TRUE;
                d->openFailLogged = FALSE;
                changed = TRUE;
            }
        }
        SetupDiDestroyDeviceInfoList(set);
    }
    for (d = g_devs; d; d = d->next)
        if (d->present && !d->seen) { d->present = FALSE; changed = TRUE; }
    return changed;
}

static BOOL UnconfiguredCablePresent(void)
{
    HDEVINFO set = SetupDiGetClassDevsW(&XLP_GUID, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    SP_DEVICE_INTERFACE_DATA ifd;
    BOOL found;
    if (set == INVALID_HANDLE_VALUE) return FALSE;
    ifd.cbSize = sizeof ifd;
    found = SetupDiEnumDeviceInterfaces(set, NULL, &XLP_GUID, 0, &ifd);
    SetupDiDestroyDeviceInfoList(set);
    return found;
}

/* ------------------------------------------------------------------ events */

static EVT *FindEvt(DWORD handle)
{
    EVT *e;
    for (e = g_evts; e; e = e->next)
        if (e->handle == handle) return e;
    return NULL;
}

static const WDU_MATCH_TABLE *MatchDev(EVT *e, DEV *d)
{
    DWORD i;
    for (i = 0; i < e->nTables; i++) {
        const WDU_MATCH_TABLE *t = &e->tables[i];
        if ((t->VendorId == 0 || t->VendorId == d->vid) && (t->ProductId == 0 || t->ProductId == d->pid)) return t;
    }
    return NULL;
}

static BOOL SeenHas(EVT *e, DWORD uid)
{
    int i;
    for (i = 0; i < MAX_SEEN; i++)
        if (e->seen[i] == uid) return TRUE;
    return FALSE;
}

static void SeenSet(EVT *e, DWORD uid, BOOL on)
{
    int i;
    for (i = 0; i < MAX_SEEN; i++) {
        if (on && e->seen[i] == 0) { e->seen[i] = uid; return; }
        if (!on && e->seen[i] == uid) { e->seen[i] = 0; return; }
    }
}

static void Queue(EVT *e, DWORD action, DEV *d, const WDU_MATCH_TABLE *t)
{
    int slot;
    if (!(e->actionMask & action) || e->qCount >= MAX_QUEUE) return;
    slot = (e->qHead + e->qCount) % MAX_QUEUE;
    e->q[slot].action = action;
    e->q[slot].uid = d->uid;
    e->q[slot].vid = d->vid;
    e->q[slot].pid = d->pid;
    if (t) e->q[slot].table = *t;
    else ZeroMemory(&e->q[slot].table, sizeof e->q[slot].table);
    e->qCount++;
    WakeAllConditionVariable(&g_cv);
}

/* Bring all events in line with the device list: report new cables as inserted and
   vanished ones as removed. Opening a cable (and loading its firmware) happens without
   g_lock held. */
static void SyncEvents(void)
{
    DEV *d;
    EVT *e;
    int pass;

    EnterCriticalSection(&g_lock);
    ScanDevicesLocked();
    for (d = g_devs; d; d = d->next) {
        BOOL wanted = FALSE;
        if (!d->present) continue;
        for (e = g_evts; e; e = e->next)
            if (!SeenHas(e, d->uid) && !e->stopped) wanted = TRUE;
        if (!wanted || d->usb) continue;
        LeaveCriticalSection(&g_lock);
        OpenDev(d);  /* needed to learn VID/PID and descriptors */
        EnterCriticalSection(&g_lock);
    }
    for (pass = 0; pass < 2; pass++) {
        for (d = g_devs; d; d = d->next) {
            for (e = g_evts; e; e = e->next) {
                if (pass == 0 && d->present && d->usb && !SeenHas(e, d->uid) && !e->stopped) {
                    const WDU_MATCH_TABLE *t = MatchDev(e, d);
                    if (!t) continue;
                    SeenSet(e, d->uid, TRUE);
                    Queue(e, WD_INSERT, d, t);
                    Log("cable %lu reported to iMPACT (event %lu)", d->uid, e->handle);
                } else if (pass == 1 && !d->present && SeenHas(e, d->uid)) {
                    SeenSet(e, d->uid, FALSE);
                    Queue(e, WD_REMOVE, d, NULL);
                    Log("cable %lu removal reported to iMPACT (event %lu)", d->uid, e->handle);
                }
            }
        }
    }
    LeaveCriticalSection(&g_lock);
    for (d = g_devs; d; d = d->next)
        if (!d->present && d->usb) CloseDev(d, "unplugged");
}

static DWORD CALLBACK HotplugThread(void *arg)
{
    (void)arg;
    for (;;) {
        BOOL any;
        WaitForSingleObject(g_hotplugWake, 3000);
        EnterCriticalSection(&g_lock);
        any = g_evts != NULL;
        LeaveCriticalSection(&g_lock);
        if (any) SyncEvents();
    }
}

static DWORD CALLBACK OnCmNotify(HCMNOTIFICATION h, PVOID ctx, CM_NOTIFY_ACTION action, PCM_NOTIFY_EVENT_DATA data,
                                 DWORD size)
{
    (void)h; (void)ctx; (void)data; (void)size;
    if (action == CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL || action == CM_NOTIFY_ACTION_DEVICEINTERFACEREMOVAL)
        SetEvent(g_hotplugWake);
    return ERROR_SUCCESS;
}

static void StartHotplug(void)
{
    CM_NOTIFY_FILTER f;
    if (g_hotplugThread) return;
    g_hotplugWake = CreateEventW(NULL, FALSE, FALSE, NULL);
    ZeroMemory(&f, sizeof f);
    f.cbSize = sizeof f;
    f.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE;
    f.u.DeviceInterface.ClassGuid = XPC_GUID;
    if (CM_Register_Notification(&f, NULL, OnCmNotify, &g_cmNotify) != CR_SUCCESS) g_cmNotify = NULL;
    g_hotplugThread = CreateThread(NULL, 0, HotplugThread, NULL, 0, NULL);
}

/* no registered events left: let go of the cables so other programs can use them */
static void ReleaseIdleDevices(void)
{
    DEV *d;
    BOOL idle;
    EnterCriticalSection(&g_lock);
    idle = g_evts == NULL;
    LeaveCriticalSection(&g_lock);
    if (!idle) return;
    for (d = g_devs; d; d = d->next) CloseDev(d, "iMPACT closed the cable");
}

static void RemoveEvtLocked(EVT *e)
{
    EVT **pp;
    for (pp = &g_evts; *pp; pp = &(*pp)->next)
        if (*pp == e) { *pp = e->next; break; }
    HeapFree(GetProcessHeap(), 0, e);
    WakeAllConditionVariable(&g_cv);
}

/* --------------------------------------------------------- ioctl handlers */

static DWORD DoEventRegister(HANDLE h, WD_EVENT *ev, DWORD size)
{
    EVT *e;
    DWORD i, n;
    if (size < sizeof(WD_EVENT)) return WD_INVALID_PARAMETER;
    if (ev->dwCardType != WD_BUS_USB) {
        Log("EVENT_REGISTER for bus type 0x%lX refused (only USB is emulated)", ev->dwCardType);
        return WD_NOT_IMPLEMENTED;
    }
    e = (EVT *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *e);
    if (!e) return WD_INSUFFICIENT_RESOURCES;
    n = ev->dwNumMatchTables;
    if (n > MAX_TABLES) n = MAX_TABLES;
    if (sizeof(WD_EVENT) + (n ? n - 1 : 0) * sizeof(WDU_MATCH_TABLE) > size + 2) n = 1;
    for (i = 0; i < n; i++) e->tables[i] = ev->matchTables[i];
    e->nTables = n;
    e->actionMask = ev->dwAction;
    e->options = ev->dwOptions;
    e->owner = h;
    EnterCriticalSection(&g_lock);
    e->handle = g_nextEvt++;
    e->next = g_evts;
    g_evts = e;
    LeaveCriticalSection(&g_lock);
    ev->hEvent = e->handle;
    {
        char tabs[200] = "", *p = tabs;
        for (i = 0; i < n && p < tabs + sizeof tabs - 12; i++)
            p += sprintf(p, " %04X:%04X", e->tables[i].VendorId, e->tables[i].ProductId);
        Log("iMPACT is looking for USB cables:%s (event %lu)", tabs, e->handle);
    }
    StartHotplug();
    SyncEvents();
    {
        DEV *d;
        BOOL any = FALSE;
        EnterCriticalSection(&g_lock);
        for (d = g_devs; d; d = d->next) any |= d->present;
        LeaveCriticalSection(&g_lock);
        if (any) return WD_STATUS_SUCCESS;
    }
    {
        if (UnconfiguredCablePresent())
            Log("  a cable without firmware (03FD:000F) is present; XilinxFwLoader should configure it in a moment");
        else
            Log("  no Platform Cable USB on WinUSB (03FD:0008) is present");
    }
    return WD_STATUS_SUCCESS;
}

static DWORD DoEventUnregister(WD_EVENT *ev)
{
    EVT *e;
    EnterCriticalSection(&g_lock);
    e = FindEvt(ev->hEvent);
    if (e) RemoveEvtLocked(e);
    LeaveCriticalSection(&g_lock);
    if (!e) return WD_INVALID_HANDLE;
    ReleaseIdleDevices();
    return WD_STATUS_SUCCESS;
}

static DWORD DoEventPull(WD_EVENT *ev, DWORD size)
{
    EVT *e;
    if (size < sizeof(WD_EVENT)) return WD_INVALID_PARAMETER;
    EnterCriticalSection(&g_lock);
    e = FindEvt(ev->hEvent);
    if (!e) { LeaveCriticalSection(&g_lock); return WD_INVALID_HANDLE; }
    ev->dwAction = 0;
    if (e->qCount) {
        int s = e->qHead;
        e->qHead = (e->qHead + 1) % MAX_QUEUE;
        e->qCount--;
        ev->dwAction = e->q[s].action;
        ev->dwStatus = 0;
        ev->dwEventId = g_nextEventId++;
        ev->dwCardType = WD_BUS_USB;
        ev->hKernelPlugIn = 0;
        ev->dwOptions = 0;
        ev->dwVendorId = e->q[s].vid;
        ev->dwProductId = e->q[s].pid;
        ev->dwUniqueID = e->q[s].uid;
        ev->dwUnionPad[0] = ev->dwUnionPad[1] = 0;
        ev->dwEventVer = 1;
        ev->dwNumMatchTables = 1;
        ev->matchTables[0] = e->q[s].table;
    }
    LeaveCriticalSection(&g_lock);
    return WD_STATUS_SUCCESS;
}

static DWORD DoIntEnable(WD_INTERRUPT *it)
{
    EVT *e;
    EnterCriticalSection(&g_lock);
    e = FindEvt(it->hInterrupt);
    if (e) { e->enabled = TRUE; e->stopped = FALSE; }
    LeaveCriticalSection(&g_lock);
    if (!e) return WD_INVALID_HANDLE;
    it->fEnableOk = TRUE;
    return WD_STATUS_SUCCESS;
}

static DWORD DoIntDisable(WD_INTERRUPT *it)
{
    EVT *e;
    EnterCriticalSection(&g_lock);
    e = FindEvt(it->hInterrupt);
    if (e) { e->enabled = FALSE; e->stopped = TRUE; WakeAllConditionVariable(&g_cv); }
    LeaveCriticalSection(&g_lock);
    if (!e) return WD_INVALID_HANDLE;
    it->fStopped = 1;
    return WD_STATUS_SUCCESS;
}

static DWORD DoIntWait(WD_INTERRUPT *it)
{
    EVT *e;
    EnterCriticalSection(&g_lock);
    for (;;) {
        e = FindEvt(it->hInterrupt);
        if (!e || e->stopped || !e->enabled || e->qCount) break;
        SleepConditionVariableCS(&g_cv, &g_lock, INFINITE);
    }
    if (e && !e->stopped && e->enabled && e->qCount) {
        it->fStopped = 0;
        it->dwCounter = ++e->counter;
        it->dwLost = 0;
    } else {
        it->fStopped = 1;
    }
    LeaveCriticalSection(&g_lock);
    return WD_STATUS_SUCCESS;
}

/* Lay the WDU_DEVICE tree out in the caller's buffer, with pointers into that buffer. */
static DWORD BuildDeviceInfo(DEV *d, BYTE *buf, DWORD cap, DWORD *need)
{
    const BYTE *c = d->cfgDesc, *end = d->cfgDesc + d->cfgLen, *p;
    DWORD nIf = 0, nAlt = 0, nEp = 0, i;
    DWORD oCfg, oIf, oAlt, oEp, oPipe, total;
    int ifIndex[256];
    WDU_DEVICE *dev;
    WDU_CONFIGURATION *cfg;
    WDU_INTERFACE *ifs;
    WDU_ALTERNATE_SETTING *alts, *curAlt = NULL;
    WDU_ENDPOINT_DESCRIPTOR *eps;
    WDU_PIPE_INFO *pipes;
    DWORD altUsed = 0, epUsed = 0;

    for (i = 0; i < 256; i++) ifIndex[i] = -1;
    for (p = c; p + 2 <= end && p[0] >= 2; p += p[0]) {
        if (p[1] == USB_INTERFACE_DESCRIPTOR_TYPE && p + 9 <= end) {
            if (ifIndex[p[2]] < 0 && nIf < WD_USB_MAX_INTERFACES) ifIndex[p[2]] = (int)nIf++;
            nAlt++;
        } else if (p[1] == USB_ENDPOINT_DESCRIPTOR_TYPE && p + 7 <= end) {
            nEp++;
        }
    }
#define ALIGN8(x) (((x) + 7) & ~7u)
    oCfg = ALIGN8(sizeof(WDU_DEVICE));
    oIf = ALIGN8(oCfg + sizeof(WDU_CONFIGURATION));
    oAlt = ALIGN8(oIf + nIf * sizeof(WDU_INTERFACE));
    oEp = ALIGN8(oAlt + nAlt * sizeof(WDU_ALTERNATE_SETTING));
    oPipe = ALIGN8(oEp + nEp * sizeof(WDU_ENDPOINT_DESCRIPTOR));
    total = ALIGN8(oPipe + nEp * sizeof(WDU_PIPE_INFO));
    *need = total;
    if (!buf || cap < total) return total;

    ZeroMemory(buf, total);
    dev = (WDU_DEVICE *)buf;
    cfg = (WDU_CONFIGURATION *)(buf + oCfg);
    ifs = (WDU_INTERFACE *)(buf + oIf);
    alts = (WDU_ALTERNATE_SETTING *)(buf + oAlt);
    eps = (WDU_ENDPOINT_DESCRIPTOR *)(buf + oEp);
    pipes = (WDU_PIPE_INFO *)(buf + oPipe);

    memcpy(&dev->Descriptor, d->devDesc, 18);
    dev->Pipe0.dwNumber = 0;
    dev->Pipe0.dwMaximumPacketSize = d->devDesc[7];
    dev->Pipe0.type = PIPE_TYPE_CONTROL;
    dev->Pipe0.direction = WDU_DIR_IN_OUT;
    dev->pConfigs = cfg;
    dev->pActiveConfig = cfg;

    cfg->Descriptor.bLength = c[0];
    cfg->Descriptor.bDescriptorType = c[1];
    cfg->Descriptor.wTotalLength = (USHORT)(c[2] | c[3] << 8);
    cfg->Descriptor.bNumInterfaces = c[4];
    cfg->Descriptor.bConfigurationValue = c[5];
    cfg->Descriptor.iConfiguration = c[6];
    cfg->Descriptor.bmAttributes = c[7];
    cfg->Descriptor.MaxPower = c[8];
    cfg->dwNumInterfaces = nIf;
    cfg->pInterfaces = ifs;

    for (p = c; p + 2 <= end && p[0] >= 2; p += p[0]) {
        if (p[1] == USB_INTERFACE_DESCRIPTOR_TYPE && p + 9 <= end) {
            int k = ifIndex[p[2]];
            if (k < 0 || altUsed >= nAlt) { curAlt = NULL; continue; }
            curAlt = &alts[altUsed++];
            memcpy(&curAlt->Descriptor, p, 9);
            curAlt->pEndpointDescriptors = &eps[epUsed];
            curAlt->pPipes = &pipes[epUsed];
            if (!ifs[k].pAlternateSettings) ifs[k].pAlternateSettings = curAlt;
            ifs[k].dwNumAltSettings++;
            if (p[3] == 0 || !ifs[k].pActiveAltSetting) ifs[k].pActiveAltSetting = curAlt;
        } else if (p[1] == USB_ENDPOINT_DESCRIPTOR_TYPE && p + 7 <= end && curAlt && epUsed < nEp) {
            WDU_ENDPOINT_DESCRIPTOR *ep = &eps[epUsed];
            WDU_PIPE_INFO *pi = &pipes[epUsed];
            epUsed++;
            ep->bLength = p[0];
            ep->bDescriptorType = p[1];
            ep->bEndpointAddress = p[2];
            ep->bmAttributes = p[3];
            ep->wMaxPacketSize = (USHORT)(p[4] | p[5] << 8);
            ep->bInterval = p[6];
            pi->dwNumber = p[2];
            pi->dwMaximumPacketSize = ep->wMaxPacketSize & 0x7FF;
            pi->type = p[3] & 3;
            pi->direction = (p[2] & 0x80) ? WDU_DIR_IN : WDU_DIR_OUT;
            pi->dwInterval = p[6];
        }
    }
    for (i = 0; i < nIf; i++) dev->pActiveInterface[i] = &ifs[i];
    return total;
#undef ALIGN8
}

static DWORD DoGetDeviceData(WDU_GET_DEVICE_DATA *g)
{
    DEV *d;
    DWORD need = 0;
    EnterCriticalSection(&g_lock);
    d = FindDevByUid(g->dwUniqueID);
    LeaveCriticalSection(&g_lock);
    if (!d || !d->present) return WD_DEVICE_NOT_FOUND;
    if (!d->usb && !OpenDev(d)) return WD_DEVICE_NOT_FOUND;
    AcquireSRWLockShared(&d->io);
    if (!d->usb || !d->cfgDesc) { ReleaseSRWLockShared(&d->io); return WD_DEVICE_NOT_FOUND; }
    BuildDeviceInfo(d, (BYTE *)g->pBuf, g->pBuf ? g->dwBytes : 0, &need);
    ReleaseSRWLockShared(&d->io);
    if (g->pBuf && g->dwBytes < need) { g->dwBytes = need; return WD_INSUFFICIENT_RESOURCES; }
    g->dwBytes = need;
    return WD_STATUS_SUCCESS;
}

/* look the cable up and hold its I/O lock shared; NULL if it is gone */
static DEV *UseDev(DWORD uid)
{
    DEV *d;
    EnterCriticalSection(&g_lock);
    d = FindDevByUid(uid);
    LeaveCriticalSection(&g_lock);
    if (!d) return NULL;
    AcquireSRWLockShared(&d->io);
    if (!d->usb) { ReleaseSRWLockShared(&d->io); return NULL; }
    return d;
}

static void DoneDev(DEV *d) { ReleaseSRWLockShared(&d->io); }

static DWORD DoTransfer(WDU_TRANSFER *t)
{
    DEV *d = UseDev(t->dwUniqueID);
    BYTE ep = (BYTE)t->dwPipeNum;
    ULONG done = 0;
    BOOL ok;
    DWORD err = 0, status;
    BOOL firmwareStarted = FALSE;

    t->dwBytesTransferred = 0;
    if (!d) return WD_DEVICE_NOT_FOUND;
    if (ep == 0) {
        WINUSB_SETUP_PACKET sp;
        ULONG len;
        const UCHAR *s = t->SetupPacket;
        sp.RequestType = s[0];
        sp.Request = s[1];
        sp.Value = (USHORT)(s[2] | s[3] << 8);
        sp.Index = (USHORT)(s[4] | s[5] << 8);
        sp.Length = (USHORT)(s[6] | s[7] << 8);
        if (sp.Length > t->dwBufferSize) sp.Length = (USHORT)t->dwBufferSize;
        len = sp.Length;
        SetPipeTimeout(d, 0, t->dwTimeout);
        ok = WinUsb_ControlTransfer(d->usb, sp, (PUCHAR)t->pBuffer, len, &done, NULL);
        if (!ok) err = GetLastError();
        /* iMPACT downloading firmware itself: CPUCS (0xE600) <- 1 holds the 8051, <- 0 starts it */
        if (ok && sp.RequestType == 0x40 && sp.Request == 0xA0 && sp.Value == CPUCS && len >= 1 && t->pBuffer) {
            BYTE v = *(BYTE *)t->pBuffer;
            if (v & 1) d->cpucsHeld = TRUE;
            else if (d->cpucsHeld) { d->cpucsHeld = FALSE; firmwareStarted = TRUE; }
        }
        if (g_verbose)
            Log("  ctrl %02X %02X %04X %04X len %lu -> %s %lu (%lu)", sp.RequestType, sp.Request, sp.Value, sp.Index,
                len, ok ? "ok" : "FAIL", done, err);
    } else {
        SetPipeTimeout(d, ep, t->dwTimeout);
        if (ep & 0x80) ok = WinUsb_ReadPipe(d->usb, ep, (PUCHAR)t->pBuffer, t->dwBufferSize, &done, NULL);
        else ok = WinUsb_WritePipe(d->usb, ep, (PUCHAR)t->pBuffer, t->dwBufferSize, &done, NULL);
        if (!ok) err = GetLastError();
        if (g_verbose)
            Log("  bulk %02X len %lu tmo %lu -> %s %lu (%lu)", ep, t->dwBufferSize, t->dwTimeout, ok ? "ok" : "FAIL", done,
                err);
    }
    t->dwBytesTransferred = done;
    status = ok ? WD_STATUS_SUCCESS : MapWinUsbError(err);
    if (!ok && !g_verbose)
        Log("transfer on pipe 0x%02X failed: Windows error %lu -> WinDriver status 0x%08lX", ep, err, status);
    if (firmwareStarted) {
        /* iMPACT downloaded firmware itself (that is ISE's xusb_xlp.hex); give it the second
           start it needs and arm the endpoints, as above */
        Log("iMPACT loaded firmware into cable %lu", d->uid);
        Sleep(300);
        LoadIseFirmware(d, 1, "second start of the firmware iMPACT loaded");
    }
    DoneDev(d);
    return status;
}

static DWORD DoSetInterface(WDU_SET_INTERFACE *s)
{
    DEV *d = UseDev(s->dwUniqueID);
    BOOL ok;
    DWORD err;
    if (!d) return WD_DEVICE_NOT_FOUND;
    if (s->dwInterfaceNum != 0) { DoneDev(d); return WD_INVALID_PARAMETER; }
    ok = WinUsb_SetCurrentAlternateSetting(d->usb, (UCHAR)s->dwAlternateSetting);
    err = GetLastError();
    ForgetPipeTimeouts(d);
    DoneDev(d);
    if (g_verbose || !ok) Log("SET_INTERFACE %lu/%lu -> %s (%lu)", s->dwInterfaceNum, s->dwAlternateSetting, ok ? "ok" : "FAILED", ok ? 0 : err);
    return ok ? WD_STATUS_SUCCESS : MapWinUsbError(err);
}

static DWORD DoPipeOp(WDU_RESET_PIPE *r, BOOL halt)
{
    DEV *d = UseDev(r->dwUniqueID);
    BOOL ok = TRUE;
    DWORD err = 0;
    BYTE ep = (BYTE)r->dwPipeNum;
    if (!d) return WD_DEVICE_NOT_FOUND;
    if (ep != 0) {
        ok = halt ? WinUsb_AbortPipe(d->usb, ep) : WinUsb_ResetPipe(d->usb, ep);
        if (!ok) err = GetLastError();
    }
    DoneDev(d);
    if (g_verbose || !ok) Log("%s pipe 0x%02X -> %s (%lu)", halt ? "HALT_TRANSFER" : "RESET_PIPE", ep, ok ? "ok" : "FAILED", err);
    return ok ? WD_STATUS_SUCCESS : MapWinUsbError(err);
}

/* --------------------------------------------------------------- dispatch */

static const char *FnName(DWORD fn)
{
    switch (fn) {
    case FN_VERSION: return "VERSION"; case FN_LICENSE: return "LICENSE";
    case FN_EVENT_REGISTER: return "EVENT_REGISTER"; case FN_EVENT_UNREGISTER: return "EVENT_UNREGISTER";
    case FN_EVENT_PULL: return "EVENT_PULL"; case FN_EVENT_SEND: return "EVENT_SEND";
    case FN_INT_ENABLE: return "INT_ENABLE"; case FN_INT_DISABLE: return "INT_DISABLE"; case FN_INT_WAIT: return "INT_WAIT";
    case FN_USB_GET_DEVICE_DATA: return "USB_GET_DEVICE_DATA"; case FN_USB_SET_INTERFACE: return "USB_SET_INTERFACE";
    case FN_USB_RESET_PIPE: return "USB_RESET_PIPE"; case FN_USB_TRANSFER: return "USB_TRANSFER";
    case FN_USB_HALT_TRANSFER: return "USB_HALT_TRANSFER"; case FN_USB_WAKEUP: return "USB_WAKEUP";
    case FN_USB_RESET_DEVICE: return "USB_RESET_DEVICE"; case FN_SLEEP: return "SLEEP"; case FN_DEBUG_ADD: return "DEBUG_ADD";
    case FN_CARD_REGISTER: return "CARD_REGISTER"; case FN_CARD_UNREGISTER: return "CARD_UNREGISTER";
    case FN_TRANSFER: return "TRANSFER"; case FN_MULTI_TRANSFER: return "MULTI_TRANSFER";
    case FN_GET_DEVICE_PROPERTY: return "GET_DEVICE_PROPERTY";
    default: return "?";
    }
}

#define NEED(T) do { if (inSize < sizeof(T) || !in) { status = WD_INVALID_PARAMETER; goto done; } } while (0)

DWORD Emu_Ioctl(HANDLE h, DWORD code, void *in, DWORD inSize, void *out, DWORD outSize, DWORD *bytesReturned)
{
    DWORD fn = (code >> 2) & 0xFFF, status;
    (void)out; (void)outSize;
    *bytesReturned = 0;
    if ((code >> 16) != WD_IOCTL_TYPE) { status = WD_INVALID_IOCTL; goto done; }

    switch (fn) {
    case FN_VERSION: {
        WD_VERSION *v = (WD_VERSION *)in;
        NEED(WD_VERSION);
        v->dwVer = 1021;
        strcpy(v->cVer, "WinDriver v10.21 Jungo (c) 1997 - 2010 Build Date: Aug 31 2010 x86_64 64bit SYS 14:14:44");
        status = WD_STATUS_SUCCESS;
        break;
    }
    case FN_LICENSE: {
        WD_LICENSE *l = (WD_LICENSE *)in;
        NEED(WD_LICENSE);
        /* what windrvr6.sys 10.21 returns for ISE's license string */
        l->dwLicense = 0x0A051DFC;
        l->dwLicense2 = 0x00000098;
        status = WD_STATUS_SUCCESS;
        break;
    }
    case FN_EVENT_REGISTER: NEED(WD_EVENT); status = DoEventRegister(h, (WD_EVENT *)in, inSize); break;
    case FN_EVENT_UNREGISTER: NEED(WD_EVENT); status = DoEventUnregister((WD_EVENT *)in); break;
    case FN_EVENT_PULL: NEED(WD_EVENT); status = DoEventPull((WD_EVENT *)in, inSize); break;
    case FN_EVENT_SEND: status = WD_STATUS_SUCCESS; break;
    case FN_INT_ENABLE: NEED(WD_INTERRUPT); status = DoIntEnable((WD_INTERRUPT *)in); break;
    case FN_INT_DISABLE: NEED(WD_INTERRUPT); status = DoIntDisable((WD_INTERRUPT *)in); break;
    case FN_INT_WAIT: NEED(WD_INTERRUPT); status = DoIntWait((WD_INTERRUPT *)in); break;
    case FN_USB_GET_DEVICE_DATA: NEED(WDU_GET_DEVICE_DATA); status = DoGetDeviceData((WDU_GET_DEVICE_DATA *)in); break;
    case FN_USB_TRANSFER: NEED(WDU_TRANSFER); status = DoTransfer((WDU_TRANSFER *)in); break;
    case FN_USB_SET_INTERFACE: NEED(WDU_SET_INTERFACE); status = DoSetInterface((WDU_SET_INTERFACE *)in); break;
    case FN_USB_RESET_PIPE: NEED(WDU_RESET_PIPE); status = DoPipeOp((WDU_RESET_PIPE *)in, FALSE); break;
    case FN_USB_HALT_TRANSFER: NEED(WDU_RESET_PIPE); status = DoPipeOp((WDU_RESET_PIPE *)in, TRUE); break;
    case FN_USB_WAKEUP: status = WD_STATUS_SUCCESS; break;
    case FN_USB_RESET_DEVICE:
        /* WinUSB cannot cycle the port; the FX2 firmware keeps running, which is what iMPACT needs */
        Log("USB_RESET_DEVICE requested (ignored)");
        status = WD_STATUS_SUCCESS;
        break;
    case FN_SLEEP: {
        WD_SLEEP *s = (WD_SLEEP *)in;
        NEED(WD_SLEEP);
        Sleep((s->dwMicroSeconds + 999) / 1000);
        status = WD_STATUS_SUCCESS;
        break;
    }
    case FN_DEBUG_ADD: status = WD_STATUS_SUCCESS; break;
    case FN_CARD_REGISTER: case FN_CARD_UNREGISTER: case FN_TRANSFER: case FN_MULTI_TRANSFER:
        /* ISA/LPT resources: no parallel-port cables through the emulator */
        status = WD_NOT_IMPLEMENTED;
        break;
    default:
        Log("unsupported WinDriver call 0x%03lX (%s), %lu bytes", fn, FnName(fn), inSize);
        status = WD_NOT_IMPLEMENTED;
        break;
    }
done:
    if (g_verbose && fn != FN_USB_TRANSFER)
        Log("%s (0x%03lX) -> 0x%08lX", FnName(fn), fn, status);
    *bytesReturned = sizeof(DWORD);
    return status;
}

/* ---------------------------------------------------------- handle events */

void Emu_ProcessAttach(void)
{
    if (InterlockedExchange(&g_inited, 1)) return;
    InitializeCriticalSection(&g_lock);
    InitializeConditionVariable(&g_cv);
}

BOOL Emu_IsAvailable(void) { return TRUE; }

void Emu_OnOpen(HANDLE h) { (void)h; }

/* a WINDRVR6 handle closed: like the real driver, drop events registered on it */
void Emu_OnClose(HANDLE h)
{
    EVT *e, *next;
    BOOL any = FALSE;
    EnterCriticalSection(&g_lock);
    for (e = g_evts; e; e = next) {
        next = e->next;
        if (e->owner == h) { RemoveEvtLocked(e); any = TRUE; }
    }
    LeaveCriticalSection(&g_lock);
    if (any) ReleaseIdleDevices();
}
