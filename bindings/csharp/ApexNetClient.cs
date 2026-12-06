using System;
using System.Runtime.InteropServices;

namespace ApexNet
{
    public enum Status { Failed = -1, Connecting, Connected, Reconnecting, Closing, Closed }
    [Flags] public enum Direction : byte { None = 0, Left = 1, Right = 2, Up = 4, Down = 8 }

    [StructLayout(LayoutKind.Sequential)]
    public struct Entity
    {
        public uint Id, Owner, XMilli, YMilli;
        public ushort Type, Reserved;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct Stats
    {
        public ulong SentBytes, ReceivedBytes, AcknowledgedBatches, LostBatches;
        public double RttMs, JitterMs, SendTargetBytesPerSecond;
    }

    public sealed class Client : IDisposable
    {
#if APEXNET_IOS_STATIC
        private const string Library = "__Internal";
#else
        private const string Library = "apexnet";
#endif
        private IntPtr handle;
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl)] private static extern uint apexnet_abi_version();
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl)] private static extern IntPtr apexnet_last_error();
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl)] private static extern IntPtr apexnet_client_create(
            [MarshalAs(UnmanagedType.LPUTF8Str)] string address, ushort port,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string account, [MarshalAs(UnmanagedType.LPUTF8Str)] string key);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl)] private static extern void apexnet_client_destroy(IntPtr ptr);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl)] private static extern Status apexnet_client_pump(IntPtr ptr);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl)] private static extern void apexnet_client_disconnect(IntPtr ptr);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl)] private static extern int apexnet_client_set_input(IntPtr ptr, Direction direction);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl)] private static extern uint apexnet_client_player_id(IntPtr ptr);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl)] private static extern uint apexnet_client_snapshot_tick(IntPtr ptr);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl)] private static extern UIntPtr apexnet_client_entities(IntPtr ptr, [Out] Entity[] output, UIntPtr capacity);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl)] private static extern int apexnet_client_variable(IntPtr ptr, uint entity, byte key, out int value);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl)] private static extern int apexnet_client_stats(IntPtr ptr, out Stats stats);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl)] private static extern uint apexnet_client_rpc(IntPtr ptr, ushort method, uint entity, byte[] arguments, UIntPtr length);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl)] private static extern int apexnet_client_receive(IntPtr ptr, out byte channel, [Out] byte[] data, UIntPtr capacity, out UIntPtr length);

        private static string LastError() { return Marshal.PtrToStringAnsi(apexnet_last_error()); }
        private IntPtr Handle
        {
            get
            {
                if (handle == IntPtr.Zero) throw new ObjectDisposedException("ApexNet.Client");
                return handle;
            }
        }

        public Client(string address, ushort port, string account, string key)
        {
            if (apexnet_abi_version() != 1) throw new InvalidOperationException("Unsupported ApexNet ABI");
            handle = apexnet_client_create(address, port, account, key);
            if (handle == IntPtr.Zero) throw new InvalidOperationException(LastError());
        }

        public Status Pump()
        {
            Status status = apexnet_client_pump(Handle);
            if (status == Status.Failed) throw new InvalidOperationException(LastError());
            return status;
        }
        public void SetInput(Direction mask)
        {
            if (apexnet_client_set_input(Handle, mask) == 0)
                throw new ArgumentException("Invalid movement mask", "mask");
        }
        public uint PlayerId { get { return apexnet_client_player_id(Handle); } }
        public uint SnapshotTick { get { return apexnet_client_snapshot_tick(Handle); } }
        public Entity[] Entities()
        {
            uint count = apexnet_client_entities(Handle, null, UIntPtr.Zero).ToUInt32();
            var result = new Entity[count];
            apexnet_client_entities(Handle, result, new UIntPtr(count));
            return result;
        }
        public bool TryVariable(uint entity, byte key, out int value)
        {
            return apexnet_client_variable(Handle, entity, key, out value) != 0;
        }
        public Stats Statistics()
        {
            Stats result;
            apexnet_client_stats(Handle, out result);
            return result;
        }
        public uint Rpc(ushort method, uint entity, byte[] arguments)
        {
            uint size = arguments == null ? 0 : (uint)arguments.Length;
            return apexnet_client_rpc(Handle, method, entity, arguments, new UIntPtr(size));
        }
        public bool TryReceive(out byte channel, out byte[] data)
        {
            UIntPtr length;
            if (apexnet_client_receive(Handle, out channel, null, UIntPtr.Zero, out length) == 0)
            {
                data = null;
                return false;
            }
            data = new byte[length.ToUInt32()];
            return apexnet_client_receive(Handle, out channel, data, length, out length) == 1;
        }
        public void Disconnect() { apexnet_client_disconnect(Handle); }
        public void Dispose()
        {
            if (handle == IntPtr.Zero) return;
            apexnet_client_destroy(handle);
            handle = IntPtr.Zero;
        }
    }
}
