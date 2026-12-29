// XilinxFwLoader.cs
//
// User-mode firmware loader for the Xilinx Platform Cable USB (DLC9LP, FX2LP based).
//
// The unconfigured cable enumerates as USB 03FD:000F and expects the host to
// download firmware into the EZ-USB's internal RAM. On Windows that job used to
// be done by Xilinx's kernel driver xusb_xlp.sys, which Windows 11 now refuses
// to load (legacy cross-signed driver). This program does the same job through
// Microsoft's in-box WinUSB driver (bound by driver\xlp_winusb.inf):
//
//   1. write CPUCS (0xE600) = 1   -> hold the 8051 in reset
//   2. write every record of the .hex file with vendor request 0xA0
//   3. read everything back with request 0xA0 and compare
//   4. write CPUCS = 0            -> run the firmware; the cable re-enumerates
//      as 03FD:0008 (served by Xilinx/Jungo windrvr6.sys, or by WinUSB and
//      XilinxXvcServer.exe when install-xvc.ps1 has been run).
//
// Firmware: use the image embedded in xusb_xlp.sys (extract it with --extract).
// The xusb_xlp.hex shipped in ISE's data folder is a different build: it loads
// and verifies but the cable never re-enumerates on Windows (tested, DLC9LP).
//
// Usage: XilinxFwLoader.exe [--hex <file>] [--wait <seconds>] [--quiet] [--list]
//        XilinxFwLoader.exe --watch [--hex <file>]   (stay running; load every cable that appears)
//        XilinxFwLoader.exe --extract <xusb_xlp.sys> <out.hex>
//
// --watch is what the scheduled task runs (as SYSTEM, from boot). It is told by
// Windows (CM_Register_Notification) when an unconfigured cable's WinUSB interface
// appears, and also looks every 30 s in case a notification is missed. Kernel-PnP
// event-log entries are NOT a usable trigger: they are only written when Windows
// (re)configures a device's driver, not on every plug-in.
// Exit codes: 0 = loaded, or nothing to load; 1 = a load failed; 2 = bad usage / no .hex
//
// Build: csc /out:XilinxFwLoader.exe XilinxFwLoader.cs ..\common\WinUsbNative.cs

using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using Microsoft.Win32.SafeHandles;
using XilinxCable;

namespace XilinxFwLoader
{
    internal sealed class Segment
    {
        public int Address;
        public readonly List<byte> Data = new List<byte>();
    }

    internal static class Program
    {
        // Must match DeviceInterfaceGUIDs in driver\xlp_winusb.inf
        private static readonly Guid InterfaceGuid = new Guid("DDFF0F20-B888-4DDA-8DD1-14D479CAE4CA");

        private const ushort CPUCS = 0xE600;          // FX2/FX2LP CPU control/status register
        private const byte FIRMWARE_LOAD = 0xA0;      // EZ-USB built-in "internal RAM load" vendor request
        private const int CHUNK = 256;                // bytes per control transfer
        private const string ConfiguredId = "VID_03FD&PID_0008";
        private const string FirmwareName = "xusb_xlp_win.hex";   // extracted from xusb_xlp.sys

        private static bool quiet;
        private static string logPath;

        private static int Main(string[] args)
        {
            string hexArg = null;
            int waitSeconds = 0;
            bool listOnly = false, watch = false;

            if (args.Length == 3 && args[0].ToLowerInvariant() == "--extract")
            {
                try
                {
                    int n = ExtractFromDriver(args[1], args[2]);
                    Console.WriteLine("Extracted {0} firmware bytes from {1} to {2}", n, args[1], args[2]);
                    return 0;
                }
                catch (Exception ex)
                {
                    Console.Error.WriteLine("ERROR: " + ex.Message);
                    return 2;
                }
            }

            for (int i = 0; i < args.Length; i++)
            {
                string a = args[i].ToLowerInvariant();
                if (a == "--hex" && i + 1 < args.Length) hexArg = args[++i];
                else if (a == "--wait" && i + 1 < args.Length && int.TryParse(args[i + 1], out waitSeconds)) i++;
                else if (a == "--quiet") quiet = true;
                else if (a == "--list") listOnly = true;
                else if (a == "--watch") watch = true;
                else
                {
                    Console.Error.WriteLine("Usage: XilinxFwLoader.exe [--hex <file>] [--wait <seconds>] [--quiet] [--list]");
                    Console.Error.WriteLine("       XilinxFwLoader.exe --watch [--hex <file>]");
                    Console.Error.WriteLine("       XilinxFwLoader.exe --extract <xusb_xlp.sys> <out.hex>");
                    return 2;
                }
            }

            InitLog();
            if (watch) return Watch(hexArg);
            return RunLocked(hexArg, waitSeconds, listOnly);
        }

        // Serialises loads between the watcher and manual runs. If the mutex cannot
        // be opened (e.g. created by SYSTEM, we are a normal user), carry on without it.
        private static int RunLocked(string hexArg, int waitSeconds, bool listOnly)
        {
            Mutex mutex = null;
            bool owned = false;
            try
            {
                mutex = new Mutex(false, @"Global\XilinxFwLoader");
                try { owned = mutex.WaitOne(TimeSpan.FromSeconds(60)); }
                catch (AbandonedMutexException) { owned = true; }
            }
            catch (Exception)
            {
                mutex = null;
            }

            try
            {
                return Run(hexArg, waitSeconds, listOnly);
            }
            catch (Exception ex)
            {
                Log("ERROR: " + ex.Message);
                return 1;
            }
            finally
            {
                if (mutex != null)
                {
                    if (owned) mutex.ReleaseMutex();
                    mutex.Dispose();
                }
            }
        }

        private static Native.CM_NOTIFY_CALLBACK arrivalCallback;   // kept referenced: called from native code

        private static int Watch(string hexArg)
        {
            var arrived = new AutoResetEvent(true);                   // set: check once at start
            arrivalCallback = (notify, context, action, data, size) =>
            {
                if (action == Native.CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL) arrived.Set();
                return 0;
            };
            var filter = new Native.CM_NOTIFY_FILTER
            {
                cbSize = (uint)Marshal.SizeOf(typeof(Native.CM_NOTIFY_FILTER)),
                FilterType = Native.CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE,
                ClassGuid = InterfaceGuid
            };
            IntPtr registration;
            uint cr = Native.CM_Register_Notification(ref filter, IntPtr.Zero, arrivalCallback, out registration);
            Log(cr == Native.CR_SUCCESS
                ? "Watching for unconfigured cables (03FD:000F on WinUSB)."
                : string.Format("Watching for unconfigured cables by polling only (CM_Register_Notification failed: 0x{0:X}).", cr));

            quiet = true;                                             // no console in the task; log file only
            while (true)
            {
                arrived.WaitOne(TimeSpan.FromSeconds(30));
                if (FindUnconfiguredCables().Count == 0) continue;
                Thread.Sleep(300);                                    // let the device finish starting
                RunLocked(hexArg, 2, false);
            }
        }

        private static int Run(string hexArg, int waitSeconds, bool listOnly)
        {
            List<Device> devices = FindUnconfiguredCables();
            DateTime deadline = DateTime.UtcNow.AddSeconds(waitSeconds);
            while (devices.Count == 0 && DateTime.UtcNow < deadline)
            {
                Thread.Sleep(250);
                devices = FindUnconfiguredCables();
            }

            if (listOnly)
            {
                Log(string.Format("{0} unconfigured cable(s) bound to WinUSB.", devices.Count));
                foreach (var d in devices) Log("  " + d.InstanceId + "  " + d.Path);
                Log(string.Format("{0} configured cable(s) (03FD:0008) present.", CountPresent(ConfiguredId)));
                return 0;
            }

            if (devices.Count == 0)
            {
                if (!quiet) Log("No unconfigured Xilinx Platform Cable USB (03FD:000F on WinUSB) found; nothing to do.");
                return 0;
            }

            string hexPath = ResolveHex(hexArg);
            if (hexPath == null)
            {
                Log("ERROR: cannot find " + FirmwareName + " next to the loader. Run install.ps1, or extract it with " +
                    "--extract <xusb_xlp.sys> <out.hex> and pass --hex <out.hex>.");
                return 2;
            }

            List<Segment> image = ParseHex(hexPath);
            int total = 0;
            foreach (var s in image) total += s.Data.Count;
            Log(string.Format("Firmware {0}: {1} bytes in {2} segment(s).", hexPath, total, image.Count));

            int before = CountPresent(ConfiguredId);
            int failures = 0;
            foreach (var d in devices)
            {
                try
                {
                    Log("Loading firmware into " + d.InstanceId);
                    LoadDevice(d.Path, image);
                    Log("  firmware written and verified; CPU released from reset.");
                }
                catch (Exception ex)
                {
                    failures++;
                    Log("  FAILED: " + ex.Message);
                }
            }

            if (failures == devices.Count) return 1;

            // Wait for the cable to come back as 03FD:0008.
            DateTime until = DateTime.UtcNow.AddSeconds(10);
            int after = CountPresent(ConfiguredId);
            while (after <= before && DateTime.UtcNow < until)
            {
                Thread.Sleep(250);
                after = CountPresent(ConfiguredId);
            }
            if (after > before) Log("Cable re-enumerated as 03FD:0008 (configured). Done.");
            else Log("WARNING: no new 03FD:0008 device appeared within 10 s.");

            return failures == 0 ? 0 : 1;
        }

        // ---------------------------------------------------------------- firmware

        private static string ResolveHex(string hexArg)
        {
            // Deliberately no fallback to ISE's data\xusb_xlp.hex: that build does not work here.
            string c = hexArg ?? System.IO.Path.Combine(AppDomain.CurrentDomain.BaseDirectory, FirmwareName);
            return File.Exists(c) ? System.IO.Path.GetFullPath(c) : null;
        }

        // xusb_xlp.sys is built from Cypress's EZ-Loader sample: the firmware is an
        // array of INTEL_HEX_RECORD { BYTE Length; WORD Address; BYTE Type; BYTE Data[16]; }
        // (22 bytes each with natural alignment) terminated by a Type 1 record.
        // Find the longest such run and write it out as Intel HEX.
        internal static int ExtractFromDriver(string sysPath, string outPath)
        {
            const int RecSize = 22;
            byte[] b = File.ReadAllBytes(sysPath);
            int bestStart = -1, bestCount = 0;
            for (int i = 0; i + RecSize <= b.Length; i++)
            {
                int o = i, count = 0;
                while (o + RecSize <= b.Length && b[o + 4] == 0 && b[o] >= 1 && b[o] <= 16 &&
                       (b[o + 2] | b[o + 3] << 8) + b[o] <= 0x4000)
                {
                    count++;
                    o += RecSize;
                }
                bool endsWithEof = o + RecSize <= b.Length && b[o] == 0 && b[o + 4] == 1;
                if (endsWithEof && count > bestCount) { bestCount = count; bestStart = i; }
            }
            if (bestCount < 64)
                throw new InvalidDataException("no embedded EZ-USB firmware found in " + sysPath);

            var sb = new StringBuilder();
            int bytes = 0;
            for (int r = 0; r < bestCount; r++)
            {
                int o = bestStart + RecSize * r;
                int len = b[o], addr = b[o + 2] | b[o + 3] << 8;
                int sum = len + (addr >> 8) + (addr & 0xFF);
                sb.Append(':').Append(len.ToString("X2")).Append(addr.ToString("X4")).Append("00");
                for (int j = 0; j < len; j++)
                {
                    sb.Append(b[o + 5 + j].ToString("X2"));
                    sum += b[o + 5 + j];
                }
                sb.Append(((0x100 - (sum & 0xFF)) & 0xFF).ToString("X2")).Append("\r\n");
                bytes += len;
            }
            sb.Append(":00000001FF\r\n");
            File.WriteAllText(outPath, sb.ToString(), Encoding.ASCII);
            ParseHex(outPath);   // validates checksums and address range
            return bytes;
        }

        internal static List<Segment> ParseHex(string path)
        {
            var segments = new List<Segment>();
            int upper = 0, lineNo = 0;
            bool eof = false;

            foreach (string raw in File.ReadAllLines(path))
            {
                lineNo++;
                string line = raw.Trim();
                if (line.Length == 0) continue;
                if (line[0] != ':' || (line.Length - 1) % 2 != 0)
                    throw new InvalidDataException(string.Format("{0}:{1}: not an Intel HEX record", path, lineNo));

                var rec = new byte[(line.Length - 1) / 2];
                for (int i = 0; i < rec.Length; i++)
                    rec[i] = Convert.ToByte(line.Substring(1 + 2 * i, 2), 16);
                if (rec.Length < 5 || rec.Length != rec[0] + 5)
                    throw new InvalidDataException(string.Format("{0}:{1}: bad record length", path, lineNo));
                byte sum = 0;
                foreach (byte b in rec) sum += b;
                if (sum != 0)
                    throw new InvalidDataException(string.Format("{0}:{1}: checksum error", path, lineNo));

                int count = rec[0], addr = (rec[1] << 8) | rec[2], type = rec[3];
                switch (type)
                {
                    case 0x00:
                        int full = upper + addr;
                        bool internalRam = full + count <= 0x4000 || (full >= 0xE000 && full + count <= 0xE200);
                        if (!internalRam)
                            throw new InvalidDataException(string.Format(
                                "{0}:{1}: data at 0x{2:X4} is outside FX2LP internal RAM", path, lineNo, full));
                        Segment last = segments.Count > 0 ? segments[segments.Count - 1] : null;
                        if (last == null || last.Address + last.Data.Count != full)
                        {
                            last = new Segment { Address = full };
                            segments.Add(last);
                        }
                        for (int i = 0; i < count; i++) last.Data.Add(rec[4 + i]);
                        break;
                    case 0x01: eof = true; break;
                    case 0x02: upper = ((rec[4] << 8) | rec[5]) << 4; break;
                    case 0x04: upper = ((rec[4] << 8) | rec[5]) << 16; break;
                    case 0x03:
                    case 0x05: break; // start address records: not used by the FX2 loader
                    default:
                        throw new InvalidDataException(string.Format("{0}:{1}: unsupported record type {2}", path, lineNo, type));
                }
                if (eof) break;
            }
            if (!eof) throw new InvalidDataException(path + ": missing end-of-file record");
            if (segments.Count == 0) throw new InvalidDataException(path + ": no data records");
            return segments;
        }

        internal static void LoadDevice(string devicePath, List<Segment> image)
        {
            using (SafeFileHandle file = Native.CreateFile(devicePath,
                       Native.GENERIC_READ | Native.GENERIC_WRITE,
                       Native.FILE_SHARE_READ | Native.FILE_SHARE_WRITE,
                       IntPtr.Zero, Native.OPEN_EXISTING,
                       Native.FILE_ATTRIBUTE_NORMAL | Native.FILE_FLAG_OVERLAPPED, IntPtr.Zero))
            {
                if (file.IsInvalid) throw new Win32Exception(Marshal.GetLastWin32Error(), "CreateFile failed");

                IntPtr usb;
                if (!Native.WinUsb_Initialize(file, out usb))
                    throw new Win32Exception(Marshal.GetLastWin32Error(), "WinUsb_Initialize failed");
                try
                {
                    uint timeoutMs = 2000;
                    Native.WinUsb_SetPipePolicy(usb, 0, Native.PIPE_TRANSFER_TIMEOUT, 4, ref timeoutMs);

                    Write(usb, CPUCS, new byte[] { 0x01 }, 0, 1);            // hold 8051 in reset

                    foreach (Segment s in image)
                    {
                        byte[] data = s.Data.ToArray();
                        for (int off = 0; off < data.Length; off += CHUNK)
                            Write(usb, s.Address + off, data, off, Math.Min(CHUNK, data.Length - off));
                    }

                    foreach (Segment s in image)                                // verify
                    {
                        byte[] data = s.Data.ToArray();
                        for (int off = 0; off < data.Length; off += CHUNK)
                        {
                            int len = Math.Min(CHUNK, data.Length - off);
                            byte[] back = ReadAligned(usb, s.Address + off, len);
                            for (int i = 0; i < len; i++)
                                if (back[i] != data[off + i])
                                    throw new IOException(string.Format(
                                        "verify mismatch at 0x{0:X4}: wrote 0x{1:X2}, read 0x{2:X2}",
                                        s.Address + off + i, data[off + i], back[i]));
                        }
                    }

                    try
                    {
                        Write(usb, CPUCS, new byte[] { 0x00 }, 0, 1);        // run firmware
                    }
                    catch (Exception ex)
                    {
                        // The device may drop off the bus as soon as the firmware starts.
                        Log("  note: release-from-reset write reported: " + ex.Message);
                    }
                }
                finally
                {
                    Native.WinUsb_Free(usb);
                }
            }
        }

        internal static void Write(IntPtr usb, int address, byte[] buffer, int offset, int length)
        {
            var setup = new Native.WINUSB_SETUP_PACKET
            {
                RequestType = 0x40,     // host-to-device, vendor, device
                Request = FIRMWARE_LOAD,
                Value = (ushort)address,
                Index = 0,
                Length = (ushort)length
            };
            var data = new byte[length];
            Buffer.BlockCopy(buffer, offset, data, 0, length);
            uint done;
            if (!Native.WinUsb_ControlTransfer(usb, setup, data, (uint)length, out done, IntPtr.Zero))
                throw new Win32Exception(Marshal.GetLastWin32Error(),
                    string.Format("write of {0} byte(s) at 0x{1:X4} failed", length, address));
            if (done != length)
                throw new IOException(string.Format("short write at 0x{0:X4}: {1} of {2}", address, done, length));
        }

        // The cable's 0xA0 upload (RAM read) ignores bit 0 of the address: a read
        // starting at an odd address returns data from address-1 (measured on a
        // DLC9LP; writes are unaffected). Always read from an even address and
        // drop the leading byte when needed.
        internal static byte[] ReadAligned(IntPtr usb, int address, int length)
        {
            int start = address & ~1;
            int pad = address - start;
            byte[] raw = Read(usb, start, length + pad);
            if (pad == 0) return raw;
            var data = new byte[length];
            Buffer.BlockCopy(raw, pad, data, 0, length);
            return data;
        }

        internal static byte[] Read(IntPtr usb, int address, int length)
        {
            var setup = new Native.WINUSB_SETUP_PACKET
            {
                RequestType = 0xC0,     // device-to-host, vendor, device
                Request = FIRMWARE_LOAD,
                Value = (ushort)address,
                Index = 0,
                Length = (ushort)length
            };
            var data = new byte[length];
            uint done;
            if (!Native.WinUsb_ControlTransfer(usb, setup, data, (uint)length, out done, IntPtr.Zero))
                throw new Win32Exception(Marshal.GetLastWin32Error(),
                    string.Format("read of {0} byte(s) at 0x{1:X4} failed", length, address));
            if (done != length)
                throw new IOException(string.Format("short read at 0x{0:X4}: {1} of {2}", address, done, length));
            return data;
        }

        // ---------------------------------------------------------------- devices

        internal static List<Device> FindUnconfiguredCables()
        {
            return DeviceEnum.FindInterfaces(InterfaceGuid);
        }

        private static int CountPresent(string idFragment)
        {
            return DeviceEnum.CountPresent(idFragment);
        }

        // ---------------------------------------------------------------- logging

        private static void InitLog()
        {
            try
            {
                string dir = System.IO.Path.Combine(
                    Environment.GetFolderPath(Environment.SpecialFolder.CommonApplicationData), "XilinxFwLoader");
                Directory.CreateDirectory(dir);
                logPath = System.IO.Path.Combine(dir, "loader.log");
                var fi = new FileInfo(logPath);
                if (fi.Exists && fi.Length > 512 * 1024)
                {
                    string old = logPath + ".old";
                    if (File.Exists(old)) File.Delete(old);
                    File.Move(logPath, old);
                }
            }
            catch
            {
                logPath = null;   // logging to file is best-effort
            }
        }

        private static void Log(string message)
        {
            if (!quiet) Console.WriteLine(message);
            if (logPath == null) return;
            try
            {
                File.AppendAllText(logPath,
                    DateTime.Now.ToString("yyyy-MM-dd HH:mm:ss") + "  " + message + Environment.NewLine);
            }
            catch
            {
                // ignore
            }
        }
    }
}
