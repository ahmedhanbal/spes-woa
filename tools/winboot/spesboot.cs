// spesboot recovery|android: restart the phone from Windows into OrangeFox or Android. Needs administrator rights.
// Writes only to Android's misc partition, 4 KiB each: block 0 = "boot-recovery" (what Android does for "reboot recovery"),
// block 240 = a request for our UEFI menu to go to slot a, used when the menu itself runs from slot b (AbSlot.c).
// The A/B tables are never written from Windows.
using System;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Windows.Forms;
using Microsoft.Win32.SafeHandles;

static class SpesBoot {
  const int BS = 4096;
  [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
  static extern SafeFileHandle CreateFile(string n, uint a, uint s, IntPtr sec, uint d, uint f, IntPtr t);

  static FileStream Open(int disk, bool write) {
    var h = CreateFile(@"\\.\PhysicalDrive" + disk, write ? 0xC0000000u : 0x80000000u, 3, IntPtr.Zero, 3, write ? 0x80000000u : 0, IntPtr.Zero);
    return h.IsInvalid ? null : new FileStream(h, write ? FileAccess.ReadWrite : FileAccess.Read, 1);
  }
  static byte[] Read(FileStream f, long block, int blocks) {
    var b = new byte[BS * blocks]; f.Position = block * BS; int got = 0;
    while (got < b.Length) { int r = f.Read(b, got, b.Length - got); if (r <= 0) throw new IOException("short read"); got += r; }
    return b;
  }
  // the disk that has both "misc" (1 MiB) and "win" in a GPT of 4 KiB sectors: the phone's own storage and nothing else
  static bool Find(out int disk, out long misc) {
    for (disk = 0; disk < 16; disk++) {
      misc = -1; bool win = false;
      try {
        using (var f = Open(disk, false)) {
          if (f == null) continue;
          var g = Read(f, 1, 5);
          if (Encoding.ASCII.GetString(g, 0, 8) != "EFI PART" || BitConverter.ToInt64(g, 72) != 2 || BitConverter.ToUInt32(g, 84) != 128) continue;
          int n = (int)Math.Min(BitConverter.ToUInt32(g, 80), 128);
          for (int i = 0; i < n; i++) {
            int o = BS + i * 128; string name = Encoding.Unicode.GetString(g, o + 56, 72).TrimEnd('\0');
            long a = BitConverter.ToInt64(g, o + 32), z = BitConverter.ToInt64(g, o + 40);
            if (name == "misc" && z - a + 1 == 256) misc = a;
            if (name == "win") win = true;
          }
        }
      } catch (IOException) { continue; }
      if (misc > 0 && win) return true;
    }
    disk = -1; misc = -1; return false;
  }
  // our menu runs from slot b: boot_b has the "active" bit. With slot a active the menu does not run at the restart, the
  // request would stay behind and send the first start from slot b to Android (happened on 2026-12-14).
  static bool SlotB() {
    for (int disk = 0; disk < 16; disk++) {
      try {
        using (var f = Open(disk, false)) {
          if (f == null) continue;
          var g = Read(f, 1, 5);
          if (Encoding.ASCII.GetString(g, 0, 8) != "EFI PART" || BitConverter.ToInt64(g, 72) != 2 || BitConverter.ToUInt32(g, 84) != 128) continue;
          int n = (int)Math.Min(BitConverter.ToUInt32(g, 80), 128);
          for (int i = 0; i < n; i++) {
            int o = BS + i * 128;
            if (Encoding.Unicode.GetString(g, o + 56, 72).TrimEnd('\0') == "boot_b") return (BitConverter.ToInt64(g, o + 48) >> 50 & 1) == 1;
          }
        }
      } catch (IOException) { }
    }
    throw new IOException("the boot slots could not be read");
  }
  static void Put(FileStream f, long block, int clear, string text) {
    var b = Read(f, block, 1); Array.Clear(b, 0, clear); Encoding.ASCII.GetBytes(text, 0, text.Length, b, 0);
    f.Position = block * BS; f.Write(b, 0, BS); f.Flush();
    var c = Read(f, block, 1); for (int i = 0; i < BS; i++) if (b[i] != c[i]) throw new IOException("the request was not stored");
  }
  [STAThread]
  static int Main(string[] a) {
    bool recovery = a.Length == 1 && a[0] == "recovery";
    if (!recovery && !(a.Length == 1 && a[0] == "android")) { MessageBox.Show("spesboot recovery | android"); return 2; }
    try {
      int disk; long misc;
      if (!Find(out disk, out misc)) throw new IOException("the phone's storage was not found");
      if (MessageBox.Show("Restart the phone into " + (recovery ? "OrangeFox recovery" : "Android") + " now?\n\nUnsaved work is lost.",
                          "Redmi Note 11", MessageBoxButtons.OKCancel) != DialogResult.OK) return 1;
      using (var f = Open(disk, true)) {
        if (f == null) throw new Win32Exception(Marshal.GetLastWin32Error());
        Put(f, misc + 240, BS, SlotB() ? "SPES-ANDROID" : "");
        if (recovery) Put(f, misc, 32 + 32 + 768, "boot-recovery");
      }
      Process.Start(new ProcessStartInfo("shutdown.exe", "/r /t 0") { UseShellExecute = false, CreateNoWindow = true });
      return 0;
    } catch (Exception e) { MessageBox.Show("Not restarted: " + e.Message, "Redmi Note 11"); return 1; }
  }
}
