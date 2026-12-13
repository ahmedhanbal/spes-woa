// Screenshot button for the taskbar: presses Win+PrtScn. Windows saves the picture in Pictures\Screenshots.
using System;
using System.Runtime.InteropServices;
using System.Threading;

static class Shot {
  [DllImport("user32.dll")] static extern void keybd_event(byte vk, byte scan, uint flags, UIntPtr extra);
  static void Main() {
    Thread.Sleep(600);                                   // let the tap and the taskbar animation finish
    keybd_event(0x5B, 0, 1, UIntPtr.Zero); keybd_event(0x2C, 0, 1, UIntPtr.Zero);
    Thread.Sleep(50);
    keybd_event(0x2C, 0, 3, UIntPtr.Zero); keybd_event(0x5B, 0, 3, UIntPtr.Zero);
  }
}
