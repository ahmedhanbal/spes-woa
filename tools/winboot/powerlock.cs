// Locks Windows and turns the OLED off on a short press of the power button (and wakes the screen if it was off).
// The power action of Windows is set to "do nothing" in 4-buttons.cmd, because standby is not used directly. Windows keeps the
// HID System Power Down report to itself, so SpesButtons v0.5 sends the key a second time as a vendor report (page 0xFF5E, id 3).
// This program, started at sign-in, reads that one, locks the session, and sends SC_MONITORPOWER to turn the panel off.
// Second job: the back swipe of SpesTouch (Consumer AC Back, id 4) works in Edge, Explorer and the Store, but the Settings app
// ignores it and takes only Alt+Left (tried on the phone, also: Backspace and Win+Backspace do not go back there).
// powerlock.exe log: also write what arrives to %TEMP%\powerlock.log
using System;
using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Threading;
using System.Windows.Forms;

class PowerLock : NativeWindow {
  [StructLayout(LayoutKind.Sequential)] struct RAWINPUTDEVICE { public ushort Page, Usage; public uint Flags; public IntPtr Target; }
  [StructLayout(LayoutKind.Sequential)] struct POWERBROADCAST_SETTING { public Guid PowerSetting; public uint DataLength; public byte Data; }
  [DllImport("user32.dll", SetLastError = true)] static extern bool RegisterRawInputDevices(RAWINPUTDEVICE[] d, uint n, uint size);
  [DllImport("user32.dll", SetLastError = true)] static extern uint GetRawInputData(IntPtr h, uint cmd, byte[] buf, ref uint size, uint header);
  [DllImport("user32.dll", SetLastError = true)] static extern bool LockWorkStation();
  [DllImport("user32.dll", SetLastError = true)] static extern bool PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
  [DllImport("user32.dll", SetLastError = true)] static extern IntPtr RegisterPowerSettingNotification(IntPtr h, ref Guid g, uint flags);
  [DllImport("user32.dll")] static extern void mouse_event(uint flags, int dx, int dy, uint data, UIntPtr extra);
  [DllImport("kernel32.dll")] static extern uint SetThreadExecutionState(uint flags);

  [DllImport("user32.dll")] static extern IntPtr GetForegroundWindow();
  [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern IntPtr FindWindowEx(IntPtr parent, IntPtr after, string cls, string title);
  [DllImport("user32.dll")] static extern void keybd_event(byte vk, byte scan, uint flags, UIntPtr extra);

  const int WM_INPUT = 0xFF, WM_POWERBROADCAST = 0x0218, PBT_POWERSETTINGCHANGE = 0x8013;
  const uint RID_INPUT = 0x10000003, RIDEV_INPUTSINK = 0x100, WM_SYSCOMMAND = 0x0112;
  const uint MOUSEEVENTF_MOVE = 0x0001, ES_DISPLAY_REQUIRED = 0x00000002;
  static Guid GUID_CONSOLE_DISPLAY_STATE = new Guid("6FE69556-704A-47A0-8F24-C28D936FDA47");
  static readonly int Header = 8 + 2 * IntPtr.Size;         // RAWINPUTHEADER
  static string log;
  int downAt; bool down, downWasOn;
  int displayState = 1;                                     // 0 = off, 1 = on, 2 = dimmed

  static void Log(string s) { if (log != null) File.AppendAllText(log, DateTime.Now.ToString("HH:mm:ss.fff ") + s + "\r\n"); }

  PowerLock() {
    CreateHandle(new CreateParams());                       // hidden top-level window; input arrives in the background too
    var d = new[] { new RAWINPUTDEVICE { Page = 0xFF5E, Usage = 1, Flags = RIDEV_INPUTSINK, Target = Handle },
                    new RAWINPUTDEVICE { Page = 0x0C, Usage = 1, Flags = RIDEV_INPUTSINK, Target = Handle } };
    bool ok = RegisterRawInputDevices(d, (uint)d.Length, (uint)Marshal.SizeOf(typeof(RAWINPUTDEVICE)));
    IntPtr pn = RegisterPowerSettingNotification(Handle, ref GUID_CONSOLE_DISPLAY_STATE, 0);
    Log("register power key and back: " + ok + " " + Marshal.GetLastWin32Error() + " pwr=" + (pn != IntPtr.Zero));
  }

  protected override void WndProc(ref Message m) {
    if (m.Msg == WM_INPUT) Input(m.LParam);
    else if (m.Msg == WM_POWERBROADCAST && m.WParam.ToInt32() == PBT_POWERSETTINGCHANGE && m.LParam != IntPtr.Zero) {
      var s = (POWERBROADCAST_SETTING)Marshal.PtrToStructure(m.LParam, typeof(POWERBROADCAST_SETTING));
      if (s.PowerSetting == GUID_CONSOLE_DISPLAY_STATE && s.DataLength >= 1) {
        displayState = s.Data;
        Log("display state: " + displayState);
      }
    }
    base.WndProc(ref m);
  }

  // The Settings app is a CoreWindow of SystemSettings.exe inside a frame window of another process.
  static bool SettingsInFront() {
    IntPtr core = FindWindowEx(GetForegroundWindow(), IntPtr.Zero, "Windows.UI.Core.CoreWindow", null);
    uint pid;
    if (core == IntPtr.Zero || GetWindowThreadProcessId(core, out pid) == 0) return false;
    try { using (var p = Process.GetProcessById((int)pid)) return p.ProcessName == "SystemSettings"; }
    catch (ArgumentException) { return false; }
  }

  static void Back() {
    bool settings = SettingsInFront();
    Log("back, Settings in front: " + settings);
    if (!settings) return;                                  // everything else has had the AC Back itself
    keybd_event(0x12, 0, 0, UIntPtr.Zero); keybd_event(0x25, 0, 1, UIntPtr.Zero);
    Thread.Sleep(30);
    keybd_event(0x25, 0, 3, UIntPtr.Zero); keybd_event(0x12, 0, 2, UIntPtr.Zero);
  }

  static void WakeDisplay() {
    SetThreadExecutionState(ES_DISPLAY_REQUIRED);
    PostMessage((IntPtr)0xFFFF, WM_SYSCOMMAND, (IntPtr)0xF170, (IntPtr)(-1));
    mouse_event(MOUSEEVENTF_MOVE, 0, 0, 0, UIntPtr.Zero);
    Log("wake display");
  }

  static void LockAndScreenOff() {
    bool locked = LockWorkStation();
    Log("lock: " + locked);
    Thread.Sleep(250);
    bool off = PostMessage((IntPtr)0xFFFF, WM_SYSCOMMAND, (IntPtr)0xF170, (IntPtr)2);
    Log("monitor off: " + off);
  }

  void Input(IntPtr h) {
    uint size = 0;
    GetRawInputData(h, RID_INPUT, null, ref size, (uint)Header);
    if (size < Header + 10 || size > 4096) return;
    var b = new byte[size];
    if (GetRawInputData(h, RID_INPUT, b, ref size, (uint)Header) != size || BitConverter.ToInt32(b, 0) != 2) return;
    int len = BitConverter.ToInt32(b, Header), count = BitConverter.ToInt32(b, Header + 4);
    for (int i = 0; i < count && Header + 8 + (i + 1) * len <= b.Length; i++) {
      int p = Header + 8 + i * len;                         // reports: id 3, 1 = power button down; id 4, 1 = back
      if (len >= 2 && b[p] == 4 && (b[p + 1] & 1) != 0) Back();
      if (len < 2 || b[p] != 3) continue;
      bool now = (b[p + 1] & 1) != 0;
      Log("power " + (now ? "down" : "up") + " disp=" + displayState);
      if (now && !down) {
        downAt = Environment.TickCount;
        downWasOn = (displayState != 0);
        if (!downWasOn) WakeDisplay();
      }
      // a long press is the hardware reset: only a short press while the screen was on locks and turns the screen off
      if (!now && down && downWasOn && unchecked(Environment.TickCount - downAt) < 1500) LockAndScreenOff();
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
