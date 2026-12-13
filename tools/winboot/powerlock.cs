// Locks Windows on a short press of the power button, like Win+L.
// The power action of Windows is set to "do nothing" in 4-buttons.cmd, because standby crashes the GPU driver. Windows keeps the
// HID System Power Down report to itself, so SpesButtons v0.5 sends the key a second time as a vendor report (page 0xFF5E, id 3).
// This program, started at sign-in, reads that one and locks the session. No window, no polling.
// powerlock.exe log: also write what arrives to %TEMP%\powerlock.log
using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Threading;
using System.Windows.Forms;

class PowerLock : NativeWindow {
  [StructLayout(LayoutKind.Sequential)] struct RAWINPUTDEVICE { public ushort Page, Usage; public uint Flags; public IntPtr Target; }
  [DllImport("user32.dll", SetLastError = true)] static extern bool RegisterRawInputDevices(RAWINPUTDEVICE[] d, uint n, uint size);
  [DllImport("user32.dll", SetLastError = true)] static extern uint GetRawInputData(IntPtr h, uint cmd, byte[] buf, ref uint size, uint header);
  [DllImport("user32.dll", SetLastError = true)] static extern bool LockWorkStation();

  const int WM_INPUT = 0xFF; const uint RID_INPUT = 0x10000003, RIDEV_INPUTSINK = 0x100;
  static readonly int Header = 8 + 2 * IntPtr.Size;         // RAWINPUTHEADER
  static string log;
  int downAt; bool down;

  static void Log(string s) { if (log != null) File.AppendAllText(log, DateTime.Now.ToString("HH:mm:ss.fff ") + s + "\r\n"); }

  PowerLock() {
    CreateHandle(new CreateParams());                       // hidden top-level window; input arrives in the background too
    var d = new[] { new RAWINPUTDEVICE { Page = 0xFF5E, Usage = 1, Flags = RIDEV_INPUTSINK, Target = Handle } };
    bool ok = RegisterRawInputDevices(d, 1, (uint)Marshal.SizeOf(typeof(RAWINPUTDEVICE)));
    Log("register power key: " + ok + " " + Marshal.GetLastWin32Error());
  }

  protected override void WndProc(ref Message m) {
    if (m.Msg == WM_INPUT) Input(m.LParam);
    base.WndProc(ref m);
  }

  void Input(IntPtr h) {
    uint size = 0;
    GetRawInputData(h, RID_INPUT, null, ref size, (uint)Header);
    if (size < Header + 10 || size > 4096) return;
    var b = new byte[size];
    if (GetRawInputData(h, RID_INPUT, b, ref size, (uint)Header) != size || BitConverter.ToInt32(b, 0) != 2) return;
    int len = BitConverter.ToInt32(b, Header), count = BitConverter.ToInt32(b, Header + 4);
    for (int i = 0; i < count && Header + 8 + (i + 1) * len <= b.Length; i++) {
      int p = Header + 8 + i * len;                         // report: id 3, 1 = power button down
      if (len < 2 || b[p] != 3) continue;
      bool now = (b[p + 1] & 1) != 0;
      Log("power " + (now ? "down" : "up"));
      if (now && !down) downAt = Environment.TickCount;
      // a long press is the hardware reset: only a short one locks
      if (!now && down && unchecked(Environment.TickCount - downAt) < 1500) Log("lock: " + LockWorkStation());
      down = now;
    }
  }

  [STAThread] static void Main(string[] a) {
    bool first;
    if (a.Length > 0 && a[0] == "log") log = Path.Combine(Path.GetTempPath(), "powerlock.log");
    using (new Mutex(true, @"Local\SpesPowerLock", out first)) {
      if (!first) return;
      var w = new PowerLock();
      Application.Run();
      GC.KeepAlive(w);
    }
  }
}
