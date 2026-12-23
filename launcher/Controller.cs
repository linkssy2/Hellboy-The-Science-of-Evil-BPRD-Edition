using System;
using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Windows.Input;

namespace HellboyLauncher
{
    internal static class Controller
    {
        [StructLayout(LayoutKind.Sequential)]
        struct PadState
        {
            public uint Packet;
            public ushort Buttons;
            public byte LeftTrigger, RightTrigger;
            public short X, Y, RightX, RightY;
        }

        [DllImport("xinput1_4.dll", ExactSpelling = true)]
        [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
        static extern uint XInputGetState(uint index, out PadState state);

        static int player = -1;
        static long nextScan;
        static Navigation navigation;
        static bool unavailable;
        internal static bool Connected { get { return player != -1; } }
        internal static bool Activity { get { return navigation.Activity; } }

        internal static Key Poll(bool active)
        {
            if (!active)
            {
                navigation = new Navigation();
                player = -1;
                nextScan = 0;
                return Key.None;
            }
            if (unavailable || Stopwatch.GetTimestamp() < nextScan) return Key.None;
            try
            {
                PadState state;
                for (int i = 0; i < 4; ++i)
                {
                    if (player != -1 && player != i) continue;
                    if (XInputGetState((uint)i, out state) != 0) continue;
                    player = i;
                    return navigation.Input(state.Buttons, state.X, state.Y, state.RightX, state.RightY,
                                            state.LeftTrigger, state.RightTrigger);
                }
                navigation = new Navigation();
                player = -1;
                nextScan = Stopwatch.GetTimestamp() + Stopwatch.Frequency / 4;
            }
            catch (DllNotFoundException) { unavailable = true; }
            catch (EntryPointNotFoundException) { unavailable = true; }
            return Key.None;
        }

        internal struct Navigation
        {
            int held;
            bool sampled, centered;
            internal bool Activity { get; private set; }

            internal Key Input(int buttons, int x, int y, int rightX = 0, int rightY = 0,
                               int leftTrigger = 0, int rightTrigger = 0)
            {
                // Track analog presses above the XInput button bits. Use a lower
                // release threshold so a held stick cannot steal the mouse back.
                int tilt = Math.Max(Math.Abs(x), Math.Abs(y));
                int right = Math.Max(Math.Abs(rightX), Math.Abs(rightY));
                if (tilt > ((held & 0x10000) != 0 ? 10000 : 12000)) buttons |= 0x10000;
                if (right > ((held & 0x20000) != 0 ? 10000 : 12000)) buttons |= 0x20000;
                if (leftTrigger > ((held & 0x40000) != 0 ? 20 : 30)) buttons |= 0x40000;
                if (rightTrigger > ((held & 0x80000) != 0 ? 20 : 30)) buttons |= 0x80000;
                // Ignore inputs already held on connect or focus gain. A and B
                // remain usable while a direction is held, without auto-repeat.
                int pressed = sampled ? buttons & ~held : 0;
                held = buttons;
                sampled = true;
                Activity = pressed != 0;
                bool move = centered && tilt >= 18000;
                if (tilt < 10000) centered = true;
                else if (move) centered = false;
                if ((pressed & 0x2000) != 0) return Key.Escape;
                if ((pressed & 0x1000) != 0) return Key.Return;
                if ((pressed & 1) != 0) return Key.Up;
                if ((pressed & 2) != 0) return Key.Down;
                if ((pressed & 4) != 0) return Key.Left;
                if ((pressed & 8) != 0) return Key.Right;
                if (!move) return Key.None;
                if (Math.Abs(y) == tilt) return y > 0 ? Key.Up : Key.Down;
                return x < 0 ? Key.Left : Key.Right;
            }
        }
    }
}

