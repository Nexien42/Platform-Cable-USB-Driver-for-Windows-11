// WinUsbNative.cs
//
// SetupAPI + WinUSB declarations and device-interface enumeration shared by
// XilinxFwLoader.exe (firmware upload, 03FD:000F) and XilinxXvcServer.exe
// (JTAG bridge, 03FD:0008). Both devices are bound to Microsoft's in-box
// WinUSB driver by the INF files in ..\driver.

using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.Win32.SafeHandles;

namespace XilinxCable
{
    internal static class Native
    {
        public const int DIGCF_PRESENT = 0x02;
        public const int DIGCF_ALLCLASSES = 0x04;
        public const int DIGCF_DEVICEINTERFACE = 0x10;
        public const uint GENERIC_READ = 0x80000000, GENERIC_WRITE = 0x40000000;
        public const uint FILE_SHARE_READ = 1, FILE_SHARE_WRITE = 2;
        public const uint OPEN_EXISTING = 3;
        public const uint FILE_ATTRIBUTE_NORMAL = 0x80, FILE_FLAG_OVERLAPPED = 0x40000000;
        public const uint PIPE_TRANSFER_TIMEOUT = 0x03;
        public static readonly IntPtr INVALID_HANDLE_VALUE = new IntPtr(-1);

        [StructLayout(LayoutKind.Sequential)]
        public struct SP_DEVICE_INTERFACE_DATA
        {
            public int cbSize;
            public Guid InterfaceClassGuid;
            public int Flags;
            public IntPtr Reserved;
        }

        [StructLayout(LayoutKind.Sequential)]
        public struct SP_DEVINFO_DATA
        {
            public int cbSize;
            public Guid ClassGuid;
            public int DevInst;
            public IntPtr Reserved;
        }

        [StructLayout(LayoutKind.Sequential, Pack = 1)]
        public struct WINUSB_SETUP_PACKET
        {
            public byte RequestType;
            public byte Request;
            public ushort Value;
            public ushort Index;
            public ushort Length;
        }

        [StructLayout(LayoutKind.Sequential, Pack = 1)]
        public struct USB_INTERFACE_DESCRIPTOR
        {
            public byte bLength;
            public byte bDescriptorType;
            public byte bInterfaceNumber;
            public byte bAlternateSetting;
            public byte bNumEndpoints;
            public byte bInterfaceClass;
            public byte bInterfaceSubClass;
            public byte bInterfaceProtocol;
            public byte iInterface;
        }

        [StructLayout(LayoutKind.Sequential)]
        public struct WINUSB_PIPE_INFORMATION
        {
            public int PipeType;            // 0 control, 1 isochronous, 2 bulk, 3 interrupt
            public byte PipeId;
            public ushort MaximumPacketSize;
            public byte Interval;
        }

        [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Unicode)]
        public static extern IntPtr SetupDiGetClassDevs(ref Guid classGuid, string enumerator, IntPtr hwndParent, int flags);

        [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Unicode)]
        public static extern IntPtr SetupDiGetClassDevs(IntPtr classGuid, string enumerator, IntPtr hwndParent, int flags);

        [DllImport("setupapi.dll", SetLastError = true)]
        public static extern bool SetupDiEnumDeviceInterfaces(IntPtr set, IntPtr devInfo, ref Guid interfaceGuid, int index, ref SP_DEVICE_INTERFACE_DATA data);

        [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Unicode)]
        public static extern bool SetupDiGetDeviceInterfaceDetail(IntPtr set, ref SP_DEVICE_INTERFACE_DATA data, IntPtr detail, int detailSize, out int requiredSize, ref SP_DEVINFO_DATA devInfo);

        [DllImport("setupapi.dll", SetLastError = true)]
        public static extern bool SetupDiEnumDeviceInfo(IntPtr set, int index, ref SP_DEVINFO_DATA devInfo);

        [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Unicode)]
        public static extern bool SetupDiGetDeviceInstanceId(IntPtr set, ref SP_DEVINFO_DATA devInfo, StringBuilder id, int idSize, out int requiredSize);

        [DllImport("setupapi.dll", SetLastError = true)]
        public static extern bool SetupDiDestroyDeviceInfoList(IntPtr set);

        [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
        public static extern SafeFileHandle CreateFile(string name, uint access, uint share, IntPtr security, uint disposition, uint flags, IntPtr template);

        [DllImport("winusb.dll", SetLastError = true)]
        public static extern bool WinUsb_Initialize(SafeFileHandle device, out IntPtr iface);

        [DllImport("winusb.dll", SetLastError = true)]
        public static extern bool WinUsb_Free(IntPtr iface);

        [DllImport("winusb.dll", SetLastError = true)]
        public static extern bool WinUsb_SetPipePolicy(IntPtr iface, byte pipeId, uint policyType, uint valueLength, ref uint value);

        [DllImport("winusb.dll", SetLastError = true)]
        public static extern bool WinUsb_ControlTransfer(IntPtr iface, WINUSB_SETUP_PACKET setup, byte[] buffer, uint bufferLength, out uint transferred, IntPtr overlapped);

        [DllImport("winusb.dll", SetLastError = true)]
        public static extern bool WinUsb_WritePipe(IntPtr iface, byte pipeId, byte[] buffer, uint bufferLength, out uint transferred, IntPtr overlapped);

        [DllImport("winusb.dll", SetLastError = true)]
        public static extern bool WinUsb_ReadPipe(IntPtr iface, byte pipeId, byte[] buffer, uint bufferLength, out uint transferred, IntPtr overlapped);

        [DllImport("winusb.dll", SetLastError = true)]
        public static extern bool WinUsb_QueryInterfaceSettings(IntPtr iface, byte alternateInterfaceNumber, out USB_INTERFACE_DESCRIPTOR descriptor);

        [DllImport("winusb.dll", SetLastError = true)]
        public static extern bool WinUsb_QueryPipe(IntPtr iface, byte alternateInterfaceNumber, byte pipeIndex, out WINUSB_PIPE_INFORMATION pipeInformation);

        [DllImport("winusb.dll", SetLastError = true)]
        public static extern bool WinUsb_AbortPipe(IntPtr iface, byte pipeId);

        [DllImport("winusb.dll", SetLastError = true)]
        public static extern bool WinUsb_ResetPipe(IntPtr iface, byte pipeId);

        [DllImport("winusb.dll", SetLastError = true)]
        public static extern bool WinUsb_FlushPipe(IntPtr iface, byte pipeId);

        [DllImport("winusb.dll", SetLastError = true)]
        public static extern bool WinUsb_SetCurrentAlternateSetting(IntPtr iface, byte settingNumber);

        // Device-interface arrival notifications (Windows 8+); work without a window,
        // so also from a SYSTEM process in session 0.
        public const int CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE = 0;
        public const int CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL = 0;
        public const uint CR_SUCCESS = 0;

        [StructLayout(LayoutKind.Explicit, Size = 416)]   // 16-byte header + 400-byte union
        public struct CM_NOTIFY_FILTER
        {
            [FieldOffset(0)] public uint cbSize;
            [FieldOffset(4)] public uint Flags;
            [FieldOffset(8)] public int FilterType;
            [FieldOffset(12)] public uint Reserved;
            [FieldOffset(16)] public Guid ClassGuid;
        }

        [UnmanagedFunctionPointer(CallingConvention.Winapi)]
        public delegate uint CM_NOTIFY_CALLBACK(IntPtr notify, IntPtr context, int action, IntPtr eventData, uint eventDataSize);

        [DllImport("cfgmgr32.dll")]
        public static extern uint CM_Register_Notification(ref CM_NOTIFY_FILTER filter, IntPtr context, CM_NOTIFY_CALLBACK callback, out IntPtr notifyContext);
    }

    internal sealed class Device
    {
        public string Path;
        public string InstanceId;
    }

    internal static class DeviceEnum
    {
        // Present devices exposing the given WinUSB device interface GUID
        // (the DeviceInterfaceGUIDs value written by our INF files).
        public static List<Device> FindInterfaces(Guid interfaceGuid)
        {
            var result = new List<Device>();
            Guid guid = interfaceGuid;
            IntPtr set = Native.SetupDiGetClassDevs(ref guid, null, IntPtr.Zero,
                Native.DIGCF_PRESENT | Native.DIGCF_DEVICEINTERFACE);
            if (set == Native.INVALID_HANDLE_VALUE) return result;
            try
            {
                for (int index = 0; ; index++)
                {
                    var ifData = new Native.SP_DEVICE_INTERFACE_DATA();
                    ifData.cbSize = Marshal.SizeOf(ifData);
                    if (!Native.SetupDiEnumDeviceInterfaces(set, IntPtr.Zero, ref guid, index, ref ifData)) break;

                    var devInfo = new Native.SP_DEVINFO_DATA();
                    devInfo.cbSize = Marshal.SizeOf(devInfo);
                    int required;
                    Native.SetupDiGetDeviceInterfaceDetail(set, ref ifData, IntPtr.Zero, 0, out required, ref devInfo);
                    if (required <= 0) continue;

                    IntPtr detail = Marshal.AllocHGlobal(required);
                    try
                    {
                        // cbSize of SP_DEVICE_INTERFACE_DETAIL_DATA_W: 8 on 64-bit, 6 on 32-bit
                        Marshal.WriteInt32(detail, IntPtr.Size == 8 ? 8 : 6);
                        if (!Native.SetupDiGetDeviceInterfaceDetail(set, ref ifData, detail, required, out required, ref devInfo))
                            continue;
                        string path = Marshal.PtrToStringUni(new IntPtr(detail.ToInt64() + 4));

                        var id = new StringBuilder(512);
                        int idLen;
                        string instanceId = Native.SetupDiGetDeviceInstanceId(set, ref devInfo, id, id.Capacity, out idLen)
                            ? id.ToString() : "(unknown instance)";
                        result.Add(new Device { Path = path, InstanceId = instanceId });
                    }
                    finally
                    {
                        Marshal.FreeHGlobal(detail);
                    }
                }
            }
            finally
            {
                Native.SetupDiDestroyDeviceInfoList(set);
            }
            return result;
        }

        // Number of present USB devices whose instance ID contains idFragment
        // (e.g. "VID_03FD&PID_0008"), whatever driver they use.
        public static int CountPresent(string idFragment)
        {
            int count = 0;
            IntPtr set = Native.SetupDiGetClassDevs(IntPtr.Zero, "USB", IntPtr.Zero,
                Native.DIGCF_PRESENT | Native.DIGCF_ALLCLASSES);
            if (set == Native.INVALID_HANDLE_VALUE) return 0;
            try
            {
                var devInfo = new Native.SP_DEVINFO_DATA();
                devInfo.cbSize = Marshal.SizeOf(devInfo);
                var id = new StringBuilder(512);
                for (int index = 0; Native.SetupDiEnumDeviceInfo(set, index, ref devInfo); index++)
                {
                    int len;
                    if (Native.SetupDiGetDeviceInstanceId(set, ref devInfo, id, id.Capacity, out len) &&
                        id.ToString().ToUpperInvariant().Contains(idFragment))
                        count++;
                }
            }
            finally
            {
                Native.SetupDiDestroyDeviceInfoList(set);
            }
            return count;
        }
    }
}
