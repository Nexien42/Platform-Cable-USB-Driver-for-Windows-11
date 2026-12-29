// Fx2Firmware.cs - load ISE's operational firmware (data\xusb_xlp.hex) into a running
// Platform Cable USB (03FD:0008 on WinUSB) through the FX2's built-in 0xA0 request.
//
// After a plug-in the cable runs the stage-1 firmware that XilinxFwLoader uploads from
// xusb_xlp.sys (version 0x0405). It enumerates as 03FD:0008 but cannot do JTAG, and its
// handlers hang on some requests (e.g. 0xB0/0x38). iMPACT normally replaces it with
// ISE's xusb_xlp.hex (version 0x0517 in ISE 14.7) without a re-enumeration.
//
// Measured on a DLC9LP: started on top of stage 1, the operational firmware's bulk OUT
// endpoint EP2 never accepts data, even after SET_INTERFACE or SET_CONFIGURATION; started a
// second time on top of itself it works. So the image is loaded twice, ~300 ms apart, and
// then SET_INTERFACE(alt 0) makes the firmware arm its endpoints. SET_INTERFACE also resets
// WinUSB's pipe policies, so the caller must set its timeouts again afterwards.
//
// The same logic is in wdemu\wdemu.c (LoadIseFirmware) for the iMPACT redirection.

using System;
using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
using System.Threading;

namespace XilinxCable
{
    internal static class Fx2Firmware
    {
        private const ushort CPUCS = 0xE600;
        private const int CHUNK = 256;

        // Intel HEX -> 64 KB image plus a per-byte "used" map.
        public static void ParseHex(string path, out byte[] image, out bool[] used)
        {
            image = new byte[0x10000];
            used = new bool[0x10000];
            int lineNo = 0, total = 0;
            foreach (string raw in File.ReadAllLines(path))
            {
                lineNo++;
                string line = raw.Trim();
                if (line.Length == 0) continue;
                if (line[0] != ':' || (line.Length - 1) % 2 != 0)
                    throw new InvalidDataException(string.Format("{0}:{1}: not an Intel HEX record", path, lineNo));
                var rec = new byte[(line.Length - 1) / 2];
                for (int i = 0; i < rec.Length; i++) rec[i] = Convert.ToByte(line.Substring(1 + 2 * i, 2), 16);
                byte sum = 0;
                foreach (byte b in rec) sum += b;
                if (rec.Length < 5 || rec.Length != rec[0] + 5 || sum != 0)
                    throw new InvalidDataException(string.Format("{0}:{1}: bad record", path, lineNo));
                int count = rec[0], addr = rec[1] << 8 | rec[2], type = rec[3];
                if (type == 1) break;
                if (type != 0) continue;
                for (int i = 0; i < count && addr + i < 0x10000; i++)
                {
                    image[addr + i] = rec[4 + i];
                    used[addr + i] = true;
                    total++;
                }
            }
            if (total == 0) throw new InvalidDataException(path + ": no data records");
        }

        // Loads the image `passes` times, then sends SET_INTERFACE(alt 0).
        public static void LoadIntoRunningCable(IntPtr usb, byte[] image, bool[] used, int passes)
        {
            uint timeoutMs = 2000;
            for (int pass = 0; pass < passes; pass++)
            {
                Native.WinUsb_SetPipePolicy(usb, 0, Native.PIPE_TRANSFER_TIMEOUT, 4, ref timeoutMs);
                Write(usb, CPUCS, new byte[] { 1 }, 0, 1);                   // hold the 8051 in reset
                for (int a = 0; a < 0x10000; )
                {
                    if (!used[a] || a == CPUCS) { a++; continue; }
                    int start = a;
                    while (a < 0x10000 && used[a] && a != CPUCS && a - start < CHUNK) a++;
                    Write(usb, start, image, start, a - start);
                }
                Write(usb, CPUCS, new byte[] { 0 }, 0, 1);                   // run it
                Thread.Sleep(300);
            }
            if (!Native.WinUsb_SetCurrentAlternateSetting(usb, 0))
                throw new Win32Exception(Marshal.GetLastWin32Error(), "SET_INTERFACE after the firmware load failed");
        }

        private static void Write(IntPtr usb, int address, byte[] buffer, int offset, int length)
        {
            var setup = new Native.WINUSB_SETUP_PACKET
            {
                RequestType = 0x40, Request = 0xA0, Value = (ushort)address, Index = 0, Length = (ushort)length
            };
            var data = new byte[length];
            Buffer.BlockCopy(buffer, offset, data, 0, length);
            uint done;
            if (!Native.WinUsb_ControlTransfer(usb, setup, data, (uint)length, out done, IntPtr.Zero) || done != length)
                throw new Win32Exception(Marshal.GetLastWin32Error(),
                    string.Format("firmware write of {0} byte(s) at 0x{1:X4} failed", length, address));
        }
    }
}
