# Xilinx Platform Cable USB on Windows 11 (no Xilinx or Jungo kernel drivers)

Makes the **Xilinx Platform Cable USB (DLC9LP)** work on current Windows 11 builds, including
with **Memory Integrity (HVCI / Core isolation)** turned on. It does this with Microsoft's
in-box **WinUSB** driver plus user-mode software, so no Xilinx or Jungo kernel driver is needed.

ISE 14.7's **iMPACT** keeps working as usual: start it the way you always do and it finds the cable.
An optional **Xilinx Virtual Cable (XVC) server** is included for Vivado and ChipScope.

## The problem

The cable shows up in Device Manager as **code 52 or code 39** and iMPACT can't find it:

- The cable starts without firmware (USB ID `03FD:000F`). Xilinx's driver `xusb_xlp.sys` is
  meant to upload the firmware, after which the cable re-enumerates as `03FD:0008`.
- `xusb_xlp.sys` is a legacy cross-signed kernel driver. Windows 11 no longer loads it
  (CodeIntegrity events 3004 / 3089), so the cable never gets its firmware.
- AMD/Xilinx have not published a WHCP-signed replacement.
- Xilinx's cable drivers (`xusbdrvr.inf`: `xusb_xlp.sys`, `xusb_xp2.sys`, `xusbdfwu.sys`, …)
  also stop **Memory Integrity** from being turned on, because their sections are not
  page-aligned.
- iMPACT normally talks to the cable through **Jungo WinDriver** (`windrvr6.sys`), which is
  yet another old third-party kernel driver.

## What this project provides

| Part | Install script | What it does |
|---|---|---|
| Firmware loader | `install.ps1` | Binds the unconfigured cable (`03FD:000F`) to WinUSB and installs `XilinxFwLoader.exe` as a scheduled task. Whenever a cable is plugged in, the loader uploads the firmware, which it extracts at install time from the `xusb_xlp.sys` in **your own** ISE installation. |
| iMPACT over WinUSB | `install-impact.ps1` | Binds the configured cable (`03FD:0008`) to WinUSB. Installs `xpcwd64.dll`, which emulates the WinDriver 10.21 interface iMPACT uses, in user mode over WinUSB. It is loaded into ISE's 64-bit `_impact.exe` / `_impact4.exe` only (see [How it works](#how-it-works)). **Recommended.** |
| XVC server | `install-xvc.ps1` | Optional. A Xilinx Virtual Cable server on `127.0.0.1:2542` for Vivado, ChipScope or iMPACT's XVC plug-in. |

The repository contains no Xilinx files. The firmware is taken from your own ISE 14.7
installation when you install.

## Requirements

- Windows 10 or 11, x64, and an administrator account.
- **ISE 14.7** (Design Suite or Lab Tools), found through `%XILINX%` or at
  `C:\Xilinx\14.7\ISE_DS\ISE`. Pass `-IsePath` to the scripts if it is somewhere else.
- **Windows SDK** (Windows 10/11 kit). Provides `makecat.exe` and `signtool.exe`, which are
  used to sign the local WinUSB driver packages.
- **Visual Studio C++ build tools** (any edition with the x64 compiler), to build the iMPACT
  emulation (`wdemu\build.cmd`).
- .NET Framework 4, which is built into Windows. The C# parts are compiled with its `csc.exe`.

## Installation

Run in an **elevated** PowerShell, from the repository folder:

```powershell
# If you downloaded a ZIP instead of cloning, unblock the files first:
Get-ChildItem -Recurse | Unblock-File
Set-ExecutionPolicy -Scope Process Bypass

.\install.ps1            # 1. firmware loader (required)
.\wdemu\build.cmd        # 2. build the iMPACT WinDriver emulation
.\install-impact.ps1     # 3. iMPACT over WinUSB
.\install-xvc.ps1        # 4. optional: XVC server
```

Plug the cable in. In Device Manager it should appear under *Universal Serial Bus devices* with
status OK, after a few seconds as `USB\VID_03FD&PID_0008`. Each script writes a log to `logs\`.

`install-impact.ps1` ends with an `impact -batch` Identify test. If a cable and a target board
are connected, it should list the devices in your JTAG chain.

### Script options

| Script | Option | Meaning |
|---|---|---|
| `install.ps1` | `-DriverSys <path>` | Take the firmware from this `xusb_xlp.sys` |
| `install.ps1` | `-HexFile <path>` | Use this firmware (Intel HEX) instead |
| `install-impact.ps1` | `-IsePath <…\ISE_DS\ISE>` | ISE location |
| `install-impact.ps1` | `-NoIfeo` | Don't redirect iMPACT globally; create an *iMPACT (WinUSB)* Start-menu shortcut instead |
| `install-impact.ps1` | `-SkipTest` | Skip the Identify test |
| `install-xvc.ps1` | `-IsePath <…>` | ISE location |
| `install-xvc.ps1` | `-Rebind` | Rebuild and reinstall the WinUSB binding of `03FD:0008` |

## Using it

**iMPACT:** start it as usual (Start menu, Project Navigator, your own shortcuts or
`impact -batch`), then run *Initialize Chain*. The cable is reported as a Platform Cable USB
with firmware version 1303.

WinUSB gives one program at a time exclusive access to the cable. If a second iMPACT
can't connect, close the one that already has the cable open. The emulation's log
(`%LOCALAPPDATA%\XilinxFwLoader\wdemu.log`) then says `cable ... is in use by another program`.

**XVC** (if installed):

- iMPACT: *Output → Cable Setup → Open Cable Plug-in*:
  `xilinx_xvc host=localhost:2542 disableversioncheck=true`
- Vivado: `open_hw_target -xvc_url localhost:2542`

iMPACT 14.7's `xilinx_xvc` plug-in does not put the other devices of a multi-device chain into
BYPASS correctly. For chains with more than one device, use native iMPACT (`install-impact.ps1`).

## Turning on Memory Integrity

After the steps above, the cable no longer needs any Xilinx or Jungo kernel driver. To let
Windows turn on Memory Integrity, remove the drivers it reports as incompatible
(*Windows Security → Device security → Core isolation details → Review incompatible drivers*).
For the Xilinx cable drivers, in an elevated prompt:

```powershell
pnputil /enum-drivers                    # find "Original Name: xusbdrvr.inf" → Published Name oemNN.inf
pnputil /export-driver oemNN.inf C:\DriverBackup\xusbdrvr   # back it up first
pnputil /delete-driver oemNN.inf /uninstall
# Older ISE installs also left a copy in System32 with its own service:
sc.exe query XilinxFirmwareLpLoader      # if it exists: sc.exe delete XilinxFirmwareLpLoader
                                         # then delete C:\Windows\System32\drivers\xusb_xlp.sys
```

When iMPACT checks for `xusb_xlp.sys`, the emulation points it at the copy in ISE's
`bin\nt64` folder, so removing the System32 copy doesn't upset it. Other old drivers (FTDI,
Altera USB-Blaster, …) may need the same treatment. Then turn Memory integrity on and restart.

## Uninstalling

```powershell
.\uninstall-impact.ps1   # only the iMPACT redirection
.\uninstall-xvc.ps1      # only the XVC server
.\uninstall.ps1          # everything
```

Each part keeps the shared `03FD:0008` WinUSB binding while another part still uses it.
`uninstall.ps1` removes the scheduled tasks, the WinUSB driver packages and their
certificates, the Image File Execution Options entries and `C:\Program Files\XilinxFwLoader`.
If you removed Xilinx's `xusbdrvr.inf`, the cable has no driver after uninstalling until you
reinstall it (`pnputil /add-driver <backup>\xusbdrvr.inf /install`).

## How it works

### Driver binding and signing

`driver\xlp_winusb.inf` (`03FD:000F`) and `driver\xpc_winusb.inf` (`03FD:0008`) only bind the
cable to Microsoft's `winusb.sys`. They contain no driver code of their own. The scripts sign
each catalog with a **freshly generated self-signed certificate**, trust it on this PC only
(Root and TrustedPublisher), and **delete its private key right after signing**, so that
certificate can never sign anything else.

### Firmware: two stages

The Platform Cable is a Cypress FX2 microcontroller with a CPLD.

- **Stage 1:** `XilinxFwLoader.exe --watch` runs as SYSTEM from boot. When an unconfigured cable
  (`03FD:000F`) appears, it uploads the firmware embedded in Xilinx's `xusb_xlp.sys` (version
  0x0405) with the FX2's built-in `0xA0` request. The cable re-enumerates as `03FD:0008`.
- **Stage 2:** this firmware can't do JTAG yet. iMPACT, and the XVC server, load ISE's
  `data\xusb_xlp.hex` (version 0x0517 = 1303) into the running cable. Over stage 1, that image
  must be loaded **twice** about 300 ms apart and followed by a `SET_INTERFACE`; otherwise its
  bulk OUT endpoint never accepts data. `common\Fx2Firmware.cs` and `wdemu\wdemu.c` do this.

### iMPACT WinDriver emulation (`wdemu\`)

- **Emulation:** ISE 14.7 links Jungo's WinDriver client library statically and talks to
  `\\.\WINDRVR6` with `DeviceIoControl`. `xpcwd64.dll` hooks `CreateFileW`/`DeviceIoControl`
  in iMPACT's modules and answers the WinDriver 10.21 calls iMPACT uses (device enumeration,
  hot-plug events, control and bulk transfers, …) through WinUSB. It also satisfies iMPACT's
  checks for the WinDriver service and driver files. It writes a log to
  `%LOCALAPPDATA%\XilinxFwLoader\wdemu.log`, or to the file named by `XPCWD_LOG`.
- **Loading:** `install-impact.ps1` registers `xpcwd-run.exe` (console, for `_impact.exe`)
  and `xpcwd-runw.exe` (GUI, for `_impact4.exe`) as the *Image File Execution Options*
  `Debugger` of those two files. The registration uses `UseFilter` / `FilterFullPath`, so it
  applies only to the copies in ISE's `bin\nt64`.
- **Launch:** the launcher starts iMPACT as a debuggee, which skips the IFEO lookup, then
  detaches immediately and injects `xpcwd64.dll` before iMPACT's first instruction runs.
  Child processes that iMPACT starts get the DLL as well.
- **Scope:** the 32-bit iMPACT (`bin\nt`) is not affected. ISA/PCI access, which parallel-port
  cables use, is refused.

### XVC server (`xvc\`)

`XilinxXvcServer.exe` implements the XVC 1.0 protocol (`getinfo:`, `settck:`, `shift:`) over
the cable's JTAG bulk interface. It opens the cable only while a client is connected, and it
loads the stage-2 firmware when needed. `--probe` scans the chain and exits.

## Repository layout

```
install.ps1, uninstall.ps1               firmware loader (and full uninstall)
install-impact.ps1, uninstall-impact.ps1 iMPACT over WinUSB
install-xvc.ps1, uninstall-xvc.ps1       XVC server
driver\        WinUSB binding INFs for 03FD:000F and 03FD:0008
loader\        XilinxFwLoader.cs     user-mode firmware loader (C#)
xvc\           XilinxXvcServer.cs    XVC server (C#)
common\        WinUsbNative.cs (WinUSB P/Invoke), Fx2Firmware.cs (HEX parsing, double load),
               XpcBinding.ps1 (shared WinUSB binding helpers)
wdemu\         WinDriver emulation DLL, launchers and injector (C), build.cmd
```

`build\`, `logs\` and `wdemu\bin\` are created by the scripts and are not part of the repository.

## Status

Tested on Windows 11 Pro build 26300 with ISE 14.7, a Platform Cable USB DLC9LP and a
two-device XC9500XL chain:

- ✅ Firmware upload by the loader; the cable enumerates as `03FD:0008`, status OK.
- ✅ iMPACT batch mode: Identify, IDCODE, Usercode, blank check, readback and verify of both
  CPLDs.
- ✅ iMPACT GUI connects to the cable (firmware 1303).
- ✅ XVC server scans the chain.
- ✅ Running with Memory Integrity actually on, erase program verify, works.
- ⏳ Not tested yet: other Platform Cable models.

Reports from other setups are welcome. Please open an issue.

## License

MIT. See [LICENSE](LICENSE). This applies to the code in this repository only. The Xilinx
firmware and ISE files it uses come from your own ISE installation and remain under Xilinx's
license.

## Disclaimer

This is an independent project. It is not affiliated with or endorsed by AMD/Xilinx, Jungo or
Microsoft. Xilinx, ISE, iMPACT, Vivado and ChipScope are trademarks of AMD/Xilinx, and WinDriver
is a trademark of Jungo. It is provided as is, without warranty: it changes driver bindings,
installs scheduled tasks and adds Image File Execution Options entries on your PC. Read the
scripts before running them.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
