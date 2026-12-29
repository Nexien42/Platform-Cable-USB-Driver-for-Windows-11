// XilinxXvcServer.cs
//
// Xilinx Virtual Cable (XVC 1.0) server for the Xilinx Platform Cable USB
// (DLC9 / DLC9LP, configured firmware, USB 03FD:0008) bound to Microsoft's
// in-box WinUSB driver by driver\xpc_winusb.inf.
//
// Why: the cable's own Windows drivers are legacy third-party kernel drivers.
// Xilinx's xusb*.sys (xusb_xlp.sys, ...) are cross-signed, which current Windows 11
// builds no longer trust, and their sections are not page-aligned, which stops
// Memory Integrity (HVCI) from being turned on. With the firmware uploaded from
// user mode (XilinxFwLoader.exe) and this server driving JTAG from user mode, the
// cable needs no Xilinx or Jungo kernel driver at all.
//
// Clients:
//   iMPACT / ChipScope (ISE 14.x): Cable Setup -> Open Cable Plug-in:
//       xilinx_xvc host=localhost:2542 disableversioncheck=true
//   iMPACT batch:  setCable -target "xilinx_xvc host=localhost:2542 disableversioncheck=true"
//   Vivado:        open_hw_target -xvc_url localhost:2542
//
// Cable protocol (vendor request 0xB0, bulk EP 0x02 out / 0x86 in) as reverse
// engineered by Kolja Waschk (UrJTAG xpc.c) and used by xc3sprog ioxpc.cpp.
// The iMPACT capture-IR/DR workaround follows tmbinc's xvcd.
//
// Usage: XilinxXvcServer.exe [--port 2542] [--bind 127.0.0.1] [--no-impact-quirk]
//                            [--firmware <xusb_xlp.hex>] [--verbose] [--quiet]
//        XilinxXvcServer.exe --probe        (open the cable, print versions, scan the chain)
//
// --firmware: ISE's operational cable firmware, loaded when a cable still runs the stage-1
// firmware (default: xusb_xlp_ise.hex next to this program, else %XILINX%\data\xusb_xlp.hex).
//
// Build: csc /out:XilinxXvcServer.exe XilinxXvcServer.cs ..\common\WinUsbNative.cs ..\common\Fx2Firmware.cs

using System;
using System.ComponentModel;
using System.IO;
using System.Net;
using System.Net.Sockets;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using Microsoft.Win32.SafeHandles;
using XilinxCable;

namespace XilinxXvc
{
    // ------------------------------------------------------------------ cable

    internal sealed class XpcCable : IDisposable
    {
        // Must match DeviceInterfaceGUIDs in driver\xpc_winusb.inf
        public static readonly Guid InterfaceGuid = new Guid("FD93A9C5-2B97-49F6-A94A-A388AABFA084");

        private const byte REQ = 0xB0;
        private const byte EP_OUT = 0x02, EP_IN = 0x86;
        // One 0xA6 transfer carries at most 8191 bit-times: 4096 bytes out, 1024
        // bytes of TDO back. The CPLD mishandles bit counts that are a multiple
        // of 4, so such transfers get one extra dummy bit-time (no TCK, no read).
        private const int MAX_BITS = 8191;

        private readonly SafeFileHandle file;
        private readonly IntPtr usb;
        private readonly byte[] outBuf = new byte[2 * ((MAX_BITS + 1 + 3) / 4)];
        private readonly byte[] inBuf = new byte[4 * ((MAX_BITS + 31) / 32)];

        public readonly string InstanceId;
        public ushort FirmwareVersion { get; private set; }
        public ushort CpldVersion { get; private set; }
        public long Transfers { get; private set; }

        private XpcCable(Device d)
        {
            InstanceId = d.InstanceId;
            file = Native.CreateFile(d.Path, Native.GENERIC_READ | Native.GENERIC_WRITE,
                Native.FILE_SHARE_READ | Native.FILE_SHARE_WRITE, IntPtr.Zero, Native.OPEN_EXISTING,
                Native.FILE_ATTRIBUTE_NORMAL | Native.FILE_FLAG_OVERLAPPED, IntPtr.Zero);
            if (file.IsInvalid)
            {
                int err = Marshal.GetLastWin32Error();
                throw new Win32Exception(err, err == 5
                    ? "the cable is in use by another program (access denied)"
                    : "CreateFile failed: " + new Win32Exception(err).Message);
            }
            if (!Native.WinUsb_Initialize(file, out usb))
            {
                int err = Marshal.GetLastWin32Error();
                file.Dispose();
                throw new Win32Exception(err, "WinUsb_Initialize failed: " + new Win32Exception(err).Message);
            }

            try
            {
                bool hasOut = false, hasIn = false;
                Native.USB_INTERFACE_DESCRIPTOR ifd;
                if (Native.WinUsb_QueryInterfaceSettings(usb, 0, out ifd))
                {
                    for (byte i = 0; i < ifd.bNumEndpoints; i++)
                    {
                        Native.WINUSB_PIPE_INFORMATION pi;
                        if (!Native.WinUsb_QueryPipe(usb, 0, i, out pi)) continue;
                        if (pi.PipeId == EP_OUT && pi.PipeType == 2) hasOut = true;
                        if (pi.PipeId == EP_IN && pi.PipeType == 2) hasIn = true;
                    }
                }
                if (!hasOut || !hasIn)
                    throw new IOException("the device has no bulk endpoints 0x02/0x86: is it really a configured Platform Cable USB?");

                uint timeoutMs = 2000;
                Native.WinUsb_SetPipePolicy(usb, 0, Native.PIPE_TRANSFER_TIMEOUT, 4, ref timeoutMs);
                Native.WinUsb_SetPipePolicy(usb, EP_OUT, Native.PIPE_TRANSFER_TIMEOUT, 4, ref timeoutMs);
                Native.WinUsb_SetPipePolicy(usb, EP_IN, Native.PIPE_TRANSFER_TIMEOUT, 4, ref timeoutMs);
                Native.WinUsb_FlushPipe(usb, EP_IN);
            }
            catch
            {
                Native.WinUsb_Free(usb);
                file.Dispose();
                throw;
            }
        }

        // Opens the first configured cable bound to WinUSB, waiting up to waitMs
        // for one to appear (e.g. right after the firmware upload).
        public static XpcCable Open(int waitMs)
        {
            DateTime until = DateTime.UtcNow.AddMilliseconds(waitMs);
            while (true)
            {
                Exception last = null;
                foreach (Device d in DeviceEnum.FindInterfaces(InterfaceGuid))
                {
                    try { return new XpcCable(d); }
                    catch (Exception ex) { last = ex; }
                }
                if (DateTime.UtcNow >= until)
                {
                    if (last != null) throw new IOException("cannot open the cable: " + last.Message, last);
                    throw new IOException("no Xilinx Platform Cable USB found (03FD:0008 bound to WinUSB). " +
                        "Is it plugged in, and has install-xvc.ps1 been run?");
                }
                Thread.Sleep(250);
            }
        }

        // ISE's operational firmware (xusb_xlp.hex) and the version it reports once running,
        // learned the first time this process loads it (-1 = not yet).
        public static string FirmwarePath;
        private static int iseFirmwareVersion = -1;
        public bool FirmwareLoaded { get; private set; }

        private void SetTimeouts()
        {
            uint timeoutMs = 2000;
            Native.WinUsb_SetPipePolicy(usb, 0, Native.PIPE_TRANSFER_TIMEOUT, 4, ref timeoutMs);
            Native.WinUsb_SetPipePolicy(usb, EP_OUT, Native.PIPE_TRANSFER_TIMEOUT, 4, ref timeoutMs);
            Native.WinUsb_SetPipePolicy(usb, EP_IN, Native.PIPE_TRANSFER_TIMEOUT, 4, ref timeoutMs);
            Native.WinUsb_FlushPipe(usb, EP_IN);
        }

        // After a plug-in the cable runs the stage-1 firmware, which cannot do JTAG: replace it
        // with ISE's (see common\Fx2Firmware.cs). Also recovers a cable whose firmware hangs.
        private void EnsureFirmware()
        {
            ushort fw = 0;
            bool answered = true;
            try { fw = In16(0x0050, 0); }
            catch (Exception) { answered = false; }
            if (answered && fw == iseFirmwareVersion) return;
            if (FirmwarePath == null || !File.Exists(FirmwarePath))
            {
                if (!answered) throw new IOException("the cable does not answer and ISE's xusb_xlp.hex was not found (--firmware)");
                return;   // nothing to load: carry on with whatever runs
            }
            byte[] image;
            bool[] used;
            Fx2Firmware.ParseHex(FirmwarePath, out image, out used);
            Fx2Firmware.LoadIntoRunningCable(usb, image, used, 2);
            SetTimeouts();
            iseFirmwareVersion = In16(0x0050, 0);
            FirmwareLoaded = true;
        }

        // Same sequence as xc3sprog IOXPC::Init for the external JTAG chain.
        public void Init()
        {
            EnsureFirmware();
            Out(0x0028, 0x11);
            Out(0x0030, 0x08);                    // GPIO: PROG high
            FirmwareVersion = In16(0x0050, 0);
            CpldVersion = In16(0x0050, 1);
            if (FirmwareVersion == 0 && CpldVersion == 0)
                throw new IOException("the cable reports firmware/CPLD version 0: unplug it and plug it back in");
            Out(0x0010, 0);                       // outputs off
            Out(0x0028, 0x11);
            Out(0x0018, 0);                       // outputs on
            Out(0x00A6, 2);                       // 2 dummy bit-times, no TCK
            WritePipe(new byte[2], 2);
            Out(0x0028, 0x12);
        }

        // XVC semantics: for each of nbits bit-times, drive tms/tdi (LSB first in
        // each byte), pulse TCK, and return the TDO sampled for that bit.
        public void Shift(int nbits, byte[] tms, byte[] tdi, byte[] tdo)
        {
            Array.Clear(tdo, 0, (nbits + 7) / 8);
            for (int done = 0; done < nbits; )
            {
                int n = Math.Min(MAX_BITS, nbits - done);
                int bitTimes = (n & 3) == 0 ? n + 1 : n;     // dummy bit-time if a multiple of 4
                int outLen = 2 * ((bitTimes + 3) / 4);
                Array.Clear(outBuf, 0, outLen);
                for (int i = 0; i < n; i++)
                {
                    int src = done + i, w = 2 * (i >> 2), k = i & 3;
                    if ((tdi[src >> 3] >> (src & 7) & 1) != 0) outBuf[w] |= (byte)(0x01 << k);
                    if ((tms[src >> 3] >> (src & 7) & 1) != 0) outBuf[w] |= (byte)(0x10 << k);
                    outBuf[w + 1] |= (byte)(0x11 << k);      // TCK + read TDO
                }

                Out(0x00A6, (ushort)bitTimes);
                WritePipe(outBuf, outLen);
                int inLen = 2 * ((n + 15) / 16);
                ReadPipe(inBuf, inLen);
                Transfers++;

                // TDO comes back in 32-bit little-endian words, earliest bit in bit 0;
                // the last, partial word is MSB-aligned within its 16-bit half-word(s).
                int aligned = n / 32 * 32;
                int rem = n - aligned;
                int shift = rem == 0 || n % 16 == 0 ? 0 : 16 - n % 16;
                for (int i = 0; i < n; i++)
                {
                    int b = i < aligned ? i : i + shift;
                    if ((inBuf[b >> 3] >> (b & 7) & 1) != 0)
                    {
                        int dst = done + i;
                        tdo[dst >> 3] |= (byte)(1 << (dst & 7));
                    }
                }
                done += n;
            }
        }

        private void Out(ushort value, ushort index)
        {
            Control(0x40, value, index, null, 0);
        }

        private ushort In16(ushort value, ushort index)
        {
            var b = new byte[2];
            Control(0xC0, value, index, b, 2);
            return (ushort)(b[0] | b[1] << 8);
        }

        private void Control(byte requestType, ushort value, ushort index, byte[] data, int length)
        {
            var setup = new Native.WINUSB_SETUP_PACKET
            {
                RequestType = requestType, Request = REQ, Value = value, Index = index, Length = (ushort)length
            };
            uint done;
            if (!Native.WinUsb_ControlTransfer(usb, setup, data, (uint)length, out done, IntPtr.Zero))
                throw new Win32Exception(Marshal.GetLastWin32Error(),
                    string.Format("control request 0xB0 value 0x{0:X4} index 0x{1:X4} failed: {2}",
                        value, index, new Win32Exception(Marshal.GetLastWin32Error()).Message));
            if (done != length)
                throw new IOException(string.Format("control request 0x{0:X4}: {1} of {2} bytes", value, done, length));
        }

        private void WritePipe(byte[] data, int length)
        {
            uint done;
            if (!Native.WinUsb_WritePipe(usb, EP_OUT, data, (uint)length, out done, IntPtr.Zero))
            {
                int err = Marshal.GetLastWin32Error();
                Native.WinUsb_ResetPipe(usb, EP_OUT);
                throw new Win32Exception(err, "bulk write failed: " + new Win32Exception(err).Message);
            }
            if (done != length) throw new IOException(string.Format("bulk write: {0} of {1} bytes", done, length));
        }

        private void ReadPipe(byte[] data, int length)
        {
            uint done;
            if (!Native.WinUsb_ReadPipe(usb, EP_IN, data, (uint)length, out done, IntPtr.Zero))
            {
                int err = Marshal.GetLastWin32Error();
                Native.WinUsb_ResetPipe(usb, EP_IN);
                throw new Win32Exception(err, "bulk read (TDO) failed: " + new Win32Exception(err).Message);
            }
            if (done != length) throw new IOException(string.Format("bulk read (TDO): {0} of {1} bytes", done, length));
        }

        public void Dispose()
        {
            try { Out(0x0010, 0); } catch { }    // outputs off: release the target's JTAG lines
            Native.WinUsb_Free(usb);
            file.Dispose();
        }
    }

    // ------------------------------------------------------------------ JTAG state tracking

    internal enum Tap
    {
        Reset, Idle, SelectDR, CaptureDR, ShiftDR, Exit1DR, PauseDR, Exit2DR, UpdateDR,
        SelectIR, CaptureIR, ShiftIR, Exit1IR, PauseIR, Exit2IR, UpdateIR
    }

    internal static class TapMachine
    {
        private static readonly Tap[,] Next =
        {
            { Tap.Idle, Tap.Reset },          // Reset
            { Tap.Idle, Tap.SelectDR },       // Idle
            { Tap.CaptureDR, Tap.SelectIR },  // SelectDR
            { Tap.ShiftDR, Tap.Exit1DR },     // CaptureDR
            { Tap.ShiftDR, Tap.Exit1DR },     // ShiftDR
            { Tap.PauseDR, Tap.UpdateDR },    // Exit1DR
            { Tap.PauseDR, Tap.Exit2DR },     // PauseDR
            { Tap.ShiftDR, Tap.UpdateDR },    // Exit2DR
            { Tap.Idle, Tap.SelectDR },       // UpdateDR
            { Tap.CaptureIR, Tap.Reset },     // SelectIR
            { Tap.ShiftIR, Tap.Exit1IR },     // CaptureIR
            { Tap.ShiftIR, Tap.Exit1IR },     // ShiftIR
            { Tap.PauseIR, Tap.UpdateIR },    // Exit1IR
            { Tap.PauseIR, Tap.Exit2IR },     // PauseIR
            { Tap.ShiftIR, Tap.UpdateIR },    // Exit2IR
            { Tap.Idle, Tap.SelectDR },       // UpdateIR
        };

        public static Tap Step(Tap s, int tms) { return Next[(int)s, tms & 1]; }
    }

    // ------------------------------------------------------------------ server

    internal static class Program
    {
        private const int DefaultPort = 2542;
        private const int AdvertisedVector = 65536;          // bytes, reported by getinfo:
        private const int MaxBitsAccepted = 8 * 1024 * 1024; // hard cap per shift: command

        private static bool quiet, verbose, impactQuirk = true;
        private static string logPath;

        private static int Main(string[] args)
        {
            int port = DefaultPort;
            string bind = "127.0.0.1";
            bool probe = false;

            for (int i = 0; i < args.Length; i++)
            {
                string a = args[i].ToLowerInvariant();
                if (a == "--port" && i + 1 < args.Length && int.TryParse(args[i + 1], out port) && port > 0 && port < 65536) i++;
                else if (a == "--bind" && i + 1 < args.Length) bind = args[++i];
                else if (a == "--probe") probe = true;
                else if (a == "--no-impact-quirk") impactQuirk = false;
                else if (a == "--verbose") verbose = true;
                else if (a == "--quiet") quiet = true;
                else if (a == "--firmware" && i + 1 < args.Length) XpcCable.FirmwarePath = args[++i];
                else
                {
                    Console.Error.WriteLine("Usage: XilinxXvcServer.exe [--port 2542] [--bind 127.0.0.1] [--no-impact-quirk] [--firmware <hex>] [--verbose] [--quiet]");
                    Console.Error.WriteLine("       XilinxXvcServer.exe --probe");
                    return 2;
                }
            }

            if (XpcCable.FirmwarePath == null)
            {
                string mine = Path.Combine(AppDomain.CurrentDomain.BaseDirectory, "xusb_xlp_ise.hex");
                string xil = Environment.GetEnvironmentVariable("XILINX");
                string ise = string.IsNullOrEmpty(xil) ? null : Path.Combine(xil.TrimEnd('\\', '/'), @"data\xusb_xlp.hex");
                XpcCable.FirmwarePath = File.Exists(mine) ? mine : (ise != null && File.Exists(ise) ? ise : null);
            }

            if (probe)
            {
                try { return Probe(); }
                catch (Exception ex) { Console.Error.WriteLine("ERROR: " + ex.Message); return 1; }
            }

            InitLog();
            IPAddress address;
            if (!IPAddress.TryParse(bind, out address))
            {
                Log("ERROR: --bind needs an IP address, got '" + bind + "'");
                return 2;
            }

            TcpListener listener;
            try
            {
                listener = new TcpListener(address, port);
                listener.ExclusiveAddressUse = true;
                listener.Start(4);
            }
            catch (SocketException ex)
            {
                Log(string.Format("ERROR: cannot listen on {0}:{1}: {2}", address, port, ex.Message));
                return 3;
            }

            Log(string.Format("XVC server listening on {0}:{1} (iMPACT capture workaround {2}).",
                address, port, impactQuirk ? "on" : "off"));
            if (!IPAddress.IsLoopback(address))
                Log("WARNING: not bound to loopback: anyone who can reach this port can drive the JTAG cable.");

            while (true)
            {
                TcpClient client;
                try { client = listener.AcceptTcpClient(); }
                catch (SocketException ex) { Log("accept failed: " + ex.Message); Thread.Sleep(1000); continue; }

                string peer = client.Client.RemoteEndPoint != null ? client.Client.RemoteEndPoint.ToString() : "?";
                try
                {
                    Serve(client, peer);
                }
                catch (Exception ex)
                {
                    Log(string.Format("[{0}] session ended with error: {1}", peer, ex.Message));
                }
                finally
                {
                    client.Close();
                }
            }
        }

        private static void Serve(TcpClient client, string peer)
        {
            client.NoDelay = true;
            NetworkStream net = client.GetStream();
            DateTime started = DateTime.UtcNow;
            long shifts = 0, bits = 0, ignored = 0;

            Log(string.Format("[{0}] client connected", peer));
            using (XpcCable cable = XpcCable.Open(5000))
            {
                cable.Init();
                Log(string.Format("[{0}] cable {1}: firmware 0x{2:X4}, CPLD 0x{3:X4}{4}", peer, cable.InstanceId,
                    cable.FirmwareVersion, cable.CpldVersion, cable.FirmwareLoaded ? " (just loaded from " + XpcCable.FirmwarePath + ")" : ""));

                Tap state = Tap.Reset;
                var header = new byte[4];
                byte[] tms = new byte[0], tdi = new byte[0], tdo = new byte[0];

                while (true)
                {
                    string cmd = ReadCommand(net);
                    if (cmd == null) break;                                   // client closed

                    if (cmd == "getinfo:")
                    {
                        byte[] reply = Encoding.ASCII.GetBytes("xvcServer_v1.0:" + AdvertisedVector + "\n");
                        net.Write(reply, 0, reply.Length);
                        if (verbose) Log(string.Format("[{0}] getinfo", peer));
                    }
                    else if (cmd == "settck:")
                    {
                        ReadExact(net, header, 4);
                        // The cable's TCK rate is not adjustable here; report the request back.
                        net.Write(header, 0, 4);
                        if (verbose) Log(string.Format("[{0}] settck {1} ns", peer, BitConverter.ToInt32(header, 0)));
                    }
                    else if (cmd == "shift:")
                    {
                        ReadExact(net, header, 4);
                        int n = BitConverter.ToInt32(header, 0);
                        if (n < 0 || n > MaxBitsAccepted)
                            throw new InvalidDataException("shift: bit count " + n + " out of range");
                        int nb = (n + 7) / 8;
                        if (tms.Length < nb) { tms = new byte[nb]; tdi = new byte[nb]; tdo = new byte[nb]; }
                        ReadExact(net, tms, nb);
                        ReadExact(net, tdi, nb);

                        // iMPACT sends an extra capture cycle after reading IR or DR, which
                        // would load the captured value into the register; xvcd ignores it.
                        bool bogus = impactQuirk &&
                            ((state == Tap.Exit1IR && n == 5 && (tms[0] & 0x1F) == 0x17) ||
                             (state == Tap.Exit1DR && n == 4 && (tms[0] & 0x0F) == 0x0B));
                        if (bogus)
                        {
                            Array.Clear(tdo, 0, nb);
                            if (ignored++ == 0)
                                Log(string.Format("[{0}] ignoring iMPACT's extra capture cycle (logged once per session)", peer));
                        }
                        else if (n > 0)
                        {
                            cable.Shift(n, tms, tdi, tdo);
                            for (int i = 0; i < n; i++) state = TapMachine.Step(state, tms[i >> 3] >> (i & 7));
                        }
                        net.Write(tdo, 0, nb);
                        shifts++;
                        bits += n;
                        if (verbose)
                            Log(string.Format("[{0}] shift {1} bits tms={2} tdi={3} tdo={4} -> {5}{6}", peer, n,
                                Hex(tms, nb), Hex(tdi, nb), Hex(tdo, nb), state, bogus ? " (ignored)" : ""));
                    }
                    else
                    {
                        throw new InvalidDataException("unknown XVC command '" + cmd + "'");
                    }
                }

                double secs = (DateTime.UtcNow - started).TotalSeconds;
                Log(string.Format("[{0}] client disconnected after {1:0.0} s: {2} shift(s), {3} bits, {4} USB transfer(s){5}",
                    peer, secs, shifts, bits, cable.Transfers,
                    ignored > 0 ? ", " + ignored + " capture cycle(s) ignored" : ""));
            }
        }

        // Reads an XVC command name up to and including ':'. Returns null on a
        // clean end of stream before the first byte.
        private static string ReadCommand(Stream s)
        {
            var sb = new StringBuilder();
            while (sb.Length < 16)
            {
                int b = s.ReadByte();
                if (b < 0)
                {
                    if (sb.Length == 0) return null;
                    throw new EndOfStreamException("connection closed inside a command");
                }
                sb.Append((char)b);
                if (b == ':') return sb.ToString();
            }
            throw new InvalidDataException("not an XVC command: '" + sb + "'");
        }

        private static void ReadExact(Stream s, byte[] buf, int count)
        {
            for (int off = 0; off < count; )
            {
                int r = s.Read(buf, off, count - off);
                if (r <= 0) throw new EndOfStreamException("connection closed inside a command");
                off += r;
            }
        }

        private static string Hex(byte[] b, int n)
        {
            var sb = new StringBuilder();
            for (int i = 0; i < Math.Min(n, 32); i++) sb.Append(b[i].ToString("x2"));
            if (n > 32) sb.Append("...");
            return sb.ToString();
        }

        // ------------------------------------------------------------------ probe

        private static int Probe()
        {
            using (XpcCable cable = XpcCable.Open(3000))
            {
                Console.WriteLine("Cable:    " + cable.InstanceId);
                cable.Init();
                // (No GPIO read here: request 0x38 timed out on a DLC9LP with a target attached.)
                Console.WriteLine("Firmware: 0x{0:X4}   CPLD: 0x{1:X4}{2}", cable.FirmwareVersion, cable.CpldVersion,
                    cable.FirmwareLoaded ? "   (just loaded " + XpcCable.FirmwarePath + ")" : "");

                const int scanBits = 32 * 16;
                var tms = new byte[scanBits / 8];
                var tdi = new byte[scanBits / 8];
                var tdo = new byte[scanBits / 8];

                cable.Shift(5, new byte[] { 0x1F }, new byte[] { 0 }, new byte[1]);        // Test-Logic-Reset
                cable.Shift(4, new byte[] { 0x02 }, new byte[] { 0 }, new byte[1]);        // Idle, Select-DR, Capture-DR, Shift-DR
                for (int i = 0; i < tdi.Length; i++) tdi[i] = 0xFF;
                cable.Shift(scanBits, tms, tdi, tdo);                                      // IDCODE/BYPASS chain, padded with 1s
                cable.Shift(5, new byte[] { 0x1F }, new byte[] { 0 }, new byte[1]);        // back to Test-Logic-Reset

                Console.WriteLine("TDO:      " + Hex(tdo, 16) + " ...");
                bool allZero = true, allOne = true;
                foreach (byte b in tdo) { if (b != 0) allZero = false; if (b != 0xFF) allOne = false; }
                if (allZero || allOne)
                {
                    Console.WriteLine("Chain:    no devices (TDO stuck at {0}). Is a powered target connected?", allZero ? 0 : 1);
                    return 0;
                }

                int pos = 0, count = 0;
                while (pos < scanBits)
                {
                    if ((tdo[pos >> 3] >> (pos & 7) & 1) == 0)
                    {
                        Console.WriteLine("Device {0}: BYPASS (no IDCODE)", ++count);
                        pos++;
                        continue;
                    }
                    if (pos + 32 > scanBits) break;
                    uint id = 0;
                    for (int i = 0; i < 32; i++)
                        if ((tdo[(pos + i) >> 3] >> ((pos + i) & 7) & 1) != 0) id |= 1u << i;
                    if (id == 0xFFFFFFFF) break;                                           // reached the 1s padding
                    Console.WriteLine("Device {0}: IDCODE 0x{1:X8} (manufacturer 0x{2:X3}, part 0x{3:X4}, version {4})",
                        ++count, id, (id >> 1) & 0x7FF, (id >> 12) & 0xFFFF, id >> 28);
                    pos += 32;
                }
                Console.WriteLine("Chain:    {0} device(s)", count);
                return 0;
            }
        }

        // ------------------------------------------------------------------ logging

        private static void InitLog()
        {
            try
            {
                string dir = Path.Combine(
                    Environment.GetFolderPath(Environment.SpecialFolder.CommonApplicationData), "XilinxFwLoader");
                Directory.CreateDirectory(dir);
                logPath = Path.Combine(dir, "xvc.log");
                var fi = new FileInfo(logPath);
                if (fi.Exists && fi.Length > 1024 * 1024)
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
