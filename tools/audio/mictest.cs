// mictest <seconds> [file.wav] : record the main microphone (AMIC1 -> ADC1 -> SWR_MIC0 -> DEC0 -> TX_CODEC_DMA_TX_3) through
// the lab interface of SpesAudio, the mirror image of drivers/SpesSpeaker/hw.c. Without a file only levels are printed.
using System; using System.IO; using System.Runtime.InteropServices; using System.Threading; using System.Diagnostics;
static class M {
  [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)] static extern IntPtr CreateFileW(string n, uint a, uint s, IntPtr x, uint d, uint f, IntPtr t);
  [DllImport("kernel32.dll", SetLastError=true)] static extern bool DeviceIoControl(IntPtr h, uint c, byte[] i, int il, byte[] o, int ol, out int got, IntPtr ov);
  static IntPtr dev; static uint swr; static uint token = 0x9000;
  const ulong TX = 0x0A620000, VA = 0x0A740000; const uint PORT = 0xB037, ASMP = 0x0201;
  static int Io(int n, byte[] i, byte[] o) { int g; uint c = (0x8A5Du << 16) | (uint)((0x800 + n) << 2);
    if (!DeviceIoControl(dev, c, i, i == null ? 0 : i.Length, o, o == null ? 0 : o.Length, out g, IntPtr.Zero)) throw new Exception("ioctl " + n + " error " + Marshal.GetLastWin32Error()); return g; }
  static void Put(byte[] b, int o, uint v) { BitConverter.GetBytes(v).CopyTo(b, o); }
  static uint Mm(ulong pa, uint? v) { var b = new byte[272]; Put(b, 0, v.HasValue ? 1u : 0u); Put(b, 4, 1); BitConverter.GetBytes(pa).CopyTo(b, 8); if (v.HasValue) Put(b, 16, v.Value); Io(3, b, b); return BitConverter.ToUInt32(b, 16); }
  static uint Rd(ulong pa) { return Mm(pa, null); } static void Wr(ulong pa, uint v) { Mm(pa, v); }
  static void Up(ulong pa, uint mask, uint v) { Wr(pa, (Rd(pa) & ~mask) | v); }
  static void CWr(uint reg, uint v) { swr = swr % 14 + 1; Wr(VA + 0x300, (v << 24) | (1u << 20) | (swr << 16) | reg); Thread.Sleep(1); }
  static uint CRd(uint reg) { for (int k = 0; k < 40 && ((Rd(VA + 0x30C) >> 16) & 0x1F) != 0; k++) Rd(VA + 0x318);
    swr = swr % 14 + 1; Wr(VA + 0x304, (1u << 24) | (1u << 20) | (swr << 16) | reg);
    for (int k = 0; k < 20; k++) { Thread.Sleep(1); if (((Rd(VA + 0x30C) >> 16) & 0x1F) != 0) { uint r = Rd(VA + 0x318); if (((r >> 8) & 15) == swr) return r & 0xFF; } }
    throw new Exception("codec read " + reg.ToString("x")); }
  static void CUp(uint reg, uint mask, uint v) { CWr(reg, (CRd(reg) & ~mask) | v); }
  static uint[] Apr(string what, uint svc, uint src, uint dst, uint op, params uint[] dw) {
    var p = new byte[20 + 4 * dw.Length]; uint t = token++;
    Put(p, 0, 0x0250u | ((uint)p.Length << 16)); Put(p, 4, svc | (5u << 8) | (src << 16)); Put(p, 8, svc | (4u << 8) | (dst << 16)); Put(p, 12, t); Put(p, 16, op);
    for (int i = 0; i < dw.Length; i++) Put(p, 20 + 4 * i, dw[i]);
    Io(1, p, null); var r = new byte[4096]; var w = Stopwatch.StartNew();
    while (w.ElapsedMilliseconds < 2000) { int g = Io(2, null, r); if (g < 20) { Thread.Sleep(2); continue; } if (BitConverter.ToUInt32(r, 12) != t) continue;
      int h = (int)((BitConverter.ToUInt32(r, 0) >> 4) & 15) * 4; uint ro = BitConverter.ToUInt32(r, 16); var d = new uint[2]; for (int i = 0; i < 2 && h + 4 * i + 4 <= g; i++) d[i] = BitConverter.ToUInt32(r, h + 4 * i);
      uint st = ro == 0x110E8 ? d[1] : ro == 0x1036B ? d[0] : 0; if (!Quiet || st != 0) Console.WriteLine("  {0}: reply {1:x} status {2}", what, ro, st); if (st != 0) throw new Exception(what + " refused"); return d; }
    throw new Exception(what + ": no reply"); }
  static byte[] Buf(uint op, uint id, uint off, uint size, int data) { var b = new byte[24]; Put(b, 0, op); Put(b, 4, id); Put(b, 8, off); Put(b, 12, size); var o = new byte[24 + data]; Io(5, b, o); return o; }

  static void Level(string name, uint pos, uint ring, uint RING) {
    Wr(VA + 0x208, 0xFFFFFFFF); Wr(VA + 0x208, 0); Thread.Sleep(150); uint last = BitConverter.ToUInt32(Buf(2, pos, 0, 16, 16), 28); Thread.Sleep(250); uint now = BitConverter.ToUInt32(Buf(2, pos, 0, 16, 16), 28);
    double sum = 0, dc = 0; int cnt = 0, min = 99999, max = -99999; while (last != now && now < RING) { uint len = Math.Min((now > last ? now : RING) - last, 8192); var d = Buf(2, ring, last, len, (int)len);
      for (int i = 24; i + 1 < 24 + len; i += 2) { int v = BitConverter.ToInt16(d, i); sum += (double)v * v; dc += v; cnt++; min = Math.Min(min, v); max = Math.Max(max, v); } last = (last + len) % RING; }
    Console.WriteLine("{0,-34} n {1} dc {2:n0} min {3} max {4}  irq {5:x}  path {6:x} {7:x} {8:x}", name, cnt, cnt == 0 ? 0 : dc / cnt, min, max, Rd(VA + 0x200), Rd(TX + 0x400), Rd(TX + 0x404), Rd(TX + 0x418)); }
  static void Chain(uint port, uint mask, uint ppa, uint rpa, uint ring, uint pos, uint RING, string name) {
    bool p = false, a = false; int c = -1; uint pool = 3 | (1u << 16), rsz = (RING + 4095) & ~4095u; var fill = new byte[24 + 32768]; Quiet = true;
    for (int i = 24; i < fill.Length; i++) fill[i] = 0x11; for (uint o = 0; o < RING; o += 32768) { Put(fill, 0, 1); Put(fill, 4, ring); Put(fill, 8, o); uint n = Math.Min(32768, RING - o); var f = new byte[24 + n]; Array.Copy(fill, f, f.Length); Io(5, f, new byte[24]); }
    try { Apr("config", 4, 0, 0, 0x100FA, port, 0, 0, 0, 32, 0x1020C, 0, 0x102B8, 16, 1, 48000, 16, 1 | (mask << 16)); Apr("start", 4, 0, 0, 0x100E5, port); p = true;
      Apr("open", 7, ASMP, ASMP, 0x10DDA, 1u << 29, 16u << 16, 0x10C68, 0x10DDC, ppa, 1, pool, 0, rpa, 1, RING, pool, 0, 0, 1 | (16u << 16), 48000, 1 | (16u << 16), 3, 0, ppa, 1, 4096, rpa, 1, rsz); a = true;
      c = (int)(Apr("adm", 8, port, port, 0x1036A, 0x2000 | (2u << 16), 0x10312, port | (0xFFFFu << 16), 0xFFFF, 1 | (16u << 16), 48000, 3)[1] & 0xFFFF);
      Apr("route", 8, 0, 0, 0x10325, 1, 1, (ASMP >> 8) | (1u << 16), (uint)c); Apr("run", 7, ASMP, ASMP, 0x10DAA, 0, 0, 0); Thread.Sleep(200); Level(name + " port " + port.ToString("x") + " mask " + mask, pos, ring, RING); }
    catch (Exception e) { Console.WriteLine(name + " port " + port.ToString("x") + " mask " + mask + ": " + e.Message); }
    if (a) { Apr("pause", 7, ASMP, ASMP, 0x10BD3); Apr("close", 7, ASMP, ASMP, 0x10BCD); } if (c >= 0) Apr("admclose", 8, port, (uint)c, 0x10327); if (p) Apr("stop", 4, 0, 0, 0x100E6, port); Quiet = false; }
  static bool Quiet;
  static void Decs() { for (uint k = 0; k < 4; k++) { ulong b = TX + 0x400 + 0x80 * k; Wr(TX + 0x104 + 8 * k, 1); Wr(TX + 0x100 + 8 * k, 1); Wr(b, 0x44); Wr(b, 0x04); Wr(b + 4, 0x10); Up(b + 0x2C, 0x3F, 0x0A); Wr(b, 0x34); Wr(b + 0x18, 0); Wr(b + 0xC, 0); Wr(b, 0x24); } Thread.Sleep(100); }
  static void Probe(uint pos, uint ring, uint RING) {
    Action<string> L = n => Level(n, pos, ring, RING);
    Console.WriteLine("freq mclk {0:x}, codec tx rst {1:x2} tx0 {2:x2} amic {3:x2} rst {4:x2} slave irq {5:x2}", Rd(TX + 0x90), CRd(0x3456), CRd(0x3453), CRd(0x345A), CRd(0x3406), CRd(0x40));
    L("normal"); Wr(TX + 0x418, 0); L("filter off"); Wr(TX + 0x418, 2); L("filter hold");
    Wr(TX + 0x418, 0); foreach (uint m in new uint[] { 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 }) { Wr(TX + 0x100, m); L("input " + m); } Wr(TX + 0x100, 1);
    CUp(0x300E, 0x80, 0); L("codec ADC off"); CUp(0x300E, 0x80, 0x80); CWr(0x130, 0); L("codec port off"); CWr(0x130, 1);
    Wr(VA + 0x1164, 0); L("master port off"); Wr(VA + 0x1164, 0x01000103); L("all on again"); }

  static int Main(string[] a) {
    int sec = int.Parse(a[0]); string file = a.Length > 1 ? a[1] : null; const uint RING = 96000, RATE = 48000;
    dev = CreateFileW(@"\\.\SpesAudio", 0xC0000000, 3, IntPtr.Zero, 3, 0, IntPtr.Zero); if (dev == (IntPtr)(-1)) { Console.WriteLine("SpesAudio not there"); return 1; }
    var s = new byte[24]; Io(0, null, s); if (BitConverter.ToUInt32(s, 4) == 0 || BitConverter.ToInt32(s, 8) != 1) { Console.WriteLine("ADSP not ready"); return 1; }
    Console.WriteLine("codec id {0:x8}, frame banks {1:x} {2:x}, tx macro clk {3:x} {4:x} {5:x} freq {6:x}", Rd(VA + 0x538), Rd(VA + 0x101C), Rd(VA + 0x105C), Rd(TX), Rd(TX + 4), Rd(TX + 8), Rd(TX + 0x90));
    int ring = -1, pos = -1; bool port = false, asm = false, codec = false; int copp = -1, rc = 0;
    try {
      // sound chip: microphone supply 1 at 2.7 V, ADC 1 with the phone's gain (12)
      codec = true;
      CUp(0x3409, 0xF0, 0xF0); CUp(0x3408, 0x18, 0x18); CWr(0x306B, 0xFA); CUp(0x306C, 0x39, 0x01); CWr(0x3022, 0x62); Thread.Sleep(5);
      CUp(0x3457, 3, 2); CUp(0x300F, 0x40, 0x40); CUp(0x3011, 0x40, 0x40); CWr(0x300E, 0xAC); CUp(0x300F, 0x40, 0); CUp(0x300F, 0x80, 0x80); CUp(0x3010, 0x80, 0x80);
      // data wire: port 1 of the VA/TX master, slave port 0, in the bank that is not in use, then switch with 16 columns
      Wr(VA + 0x1164, 0x01000103); Wr(VA + 0x1168, 0); Wr(VA + 0x1174, 0);
      CWr(0x132, 3); CWr(0x134, 1); CWr(0x135, 0); CWr(0x138, 0); CWr(0x130, 1);
      Wr(VA + 0x105C, 0x5000F); Wr(VA + 0x300, (0x0Fu << 24) | (15u << 20) | (15u << 16) | 0x70); Thread.Sleep(10);
      // TX macro: decimator 0 from SWR_MIC0, 48 kHz, muted until the filter has settled
      // bolero 2.1 (va_macro_init, tx_macro_init): link between the VA SoundWire master and the TX macro
      foreach (uint r in new uint[] { 0xD0, 0xD4, 0xD8 }) Up(0x0A730000u + r, 0xEE, 0xCC); Up(0x0A7300DC, 0x0F, 0x0A); Up(TX + 0x42C, 0x3F, 0x0A);
      Console.WriteLine("swr mic ctl {0:x} {1:x} {2:x} ctrl {3:x}, active bank {4:x}", Rd(0x0A7300D0), Rd(0x0A7300D4), Rd(0x0A7300D8), Rd(0x0A7300DC), Rd(VA + 0x104C) & 1);
      Up(TX + 0x90, 1, 1); Wr(TX + 0x104, 1); Wr(TX + 0x100, 1); Wr(TX + 0x400, 0x14); Wr(TX + 0x400, 0x34); Wr(TX + 0x404, 0x50);
      Up(TX + 0x418, 3, 2); Up(TX + 0x418, 3, 1); Thread.Sleep(6); Wr(TX + 0x40C, 0);
      Console.WriteLine("codec: bias {0:x2} adc {1:x2} {2:x2} {3:x2} clk {4:x2} {5:x2} req {6:x2} port {7:x2} master {8:x}  irq {9:x}", CRd(0x3022), CRd(0x300E), CRd(0x300F), CRd(0x3010), CRd(0x3408), CRd(0x3409), CRd(0x3457), CRd(0x130), Rd(VA + 0x1164), Rd(VA + 0x200));
      var b = Buf(0, 0, 0, 4096, 0); pos = BitConverter.ToInt32(b, 4); uint ppa = BitConverter.ToUInt32(b, 16);
      b = Buf(0, 0, 0, RING, 0); ring = BitConverter.ToInt32(b, 4); uint rpa = BitConverter.ToUInt32(b, 16), rsz = (RING + 4095) & ~4095u;
      if (file == "ports") { Decs(); Console.WriteLine("dec0: " + Rd(TX + 0x400).ToString("x") + " sec7 " + Rd(TX + 0x42C).ToString("x") + ", freq after write " + Rd(TX + 0x90).ToString("x"));
        foreach (uint pt in new uint[] { 0xB037, 0xB039, 0xB03B, 0xB031, 0xB033, 0xB035, 0xB021, 0xB023 }) foreach (uint mk in new uint[] { 1, 2, 4, 8 }) Chain(pt, mk, ppa, rpa, (uint)ring, (uint)pos, RING, "");
        for (uint k = 0; k < 4; k++) Wr(TX + 0x400 + 0x80 * k, 4); return 0; }
      Apr("port config", 4, 0, 0, 0x100FA, PORT, 0, 0, 0, 32, 0x1020C, 0, 0x102B8, 16, 1, RATE, 16, 1 | (1u << 16));
      Apr("port start", 4, 0, 0, 0x100E5, PORT); port = true;
      uint pool = 3 | (1u << 16);
      Apr("stream open", 7, ASMP, ASMP, 0x10DDA, 1u << 29, 16u << 16, 0x10C68, 0x10DDC, ppa, 1, pool, 0, rpa, 1, RING, pool, 0, 0, 1 | (16u << 16), RATE, 1 | (16u << 16), 3, 0, ppa, 1, 4096, rpa, 1, rsz); asm = true;
      copp = (int)(Apr("device open", 8, PORT, PORT, 0x1036A, 0x2000 | (2u << 16), 0x10312, PORT | (0xFFFFu << 16), 0xFFFF, 1 | (16u << 16), RATE, 3)[1] & 0xFFFF);
      Apr("routing", 8, 0, 0, 0x10325, 1, 1, (ASMP >> 8) | (1u << 16), (uint)copp);
      Apr("run", 7, ASMP, ASMP, 0x10DAA, 0, 0, 0);
      Thread.Sleep(100); Wr(TX + 0x400, 0x24); CUp(0x300F, 0x40, 0); Thread.Sleep(200); Wr(TX + 0x404, 0x10); Up(TX + 0x418, 3, 2); Up(TX + 0x418, 3, 1);
      if (file == "probe") { Probe((uint)pos, (uint)ring, RING); return 0; }
      var pcm = new MemoryStream(); uint last = BitConverter.ToUInt32(Buf(2, (uint)pos, 0, 16, 16), 28); var w = Stopwatch.StartNew(); long n = 0; int slot = 0;
      double sum = 0, dc = 0; int cnt = 0, pk = 0, zero = 0; Console.WriteLine("recording, index {0}", last);
      while (w.ElapsedMilliseconds < sec * 1000) { Thread.Sleep(20); uint now = BitConverter.ToUInt32(Buf(2, (uint)pos, 0, 16, 16), 28); if (now >= RING) continue;
        while (last != now) { uint len = (now > last ? now : RING) - last; if (len > 8192) len = 8192; var d = Buf(2, (uint)ring, last, len, (int)len); if (file != null) pcm.Write(d, 24, (int)len);
          for (int i = 24; i + 1 < 24 + len; i += 2) { int v = BitConverter.ToInt16(d, i); sum += (double)v * v; dc += v; cnt++; if (Math.Abs(v) > pk) pk = Math.Abs(v); if (v == 0) zero++; } n += len; last = (last + len) % RING; }
        if (w.ElapsedMilliseconds / 500 > slot) { slot++; if (cnt > 0) Console.WriteLine("  {0,4:n1} s: {1} samples, rms {2:n1} peak {3} dc {4:n1} zeros {5}%", slot / 2.0, cnt, Math.Sqrt(sum / cnt), pk, dc / cnt, 100L * zero / cnt); else Console.WriteLine("  {0,4:n1} s: no new data", slot / 2.0); sum = dc = 0; cnt = pk = zero = 0; } }
      Console.WriteLine("{0} bytes in {1} ms", n, w.ElapsedMilliseconds);
      if (file != null) { var d = pcm.ToArray(); using (var f = new BinaryWriter(File.Create(file))) { f.Write(new[] { 'R','I','F','F' }); f.Write(36 + d.Length); f.Write(new[] { 'W','A','V','E','f','m','t',' ' }); f.Write(16); f.Write((short)1); f.Write((short)1); f.Write((int)RATE); f.Write((int)RATE * 2); f.Write((short)2); f.Write((short)16); f.Write(new[] { 'd','a','t','a' }); f.Write(d.Length); f.Write(d); } Console.WriteLine("saved " + file);
        // a louder copy for listening: peak at 70 %, at most 30 x
        int top = 1; for (int i = 4800; i + 1 < d.Length; i += 2) top = Math.Max(top, Math.Abs((int)BitConverter.ToInt16(d, i))); double g = Math.Max(1, Math.Min(30, 22900.0 / top)); var all = File.ReadAllBytes(file);
        for (int i = 44; i + 1 < all.Length; i += 2) BitConverter.GetBytes((short)Math.Max(-32768, Math.Min(32767, BitConverter.ToInt16(all, i) * g))).CopyTo(all, i); File.WriteAllBytes(file.Replace(".wav", "-loud.wav"), all); Console.WriteLine("peak {0}, copy amplified {1:n1} x", top, g); }
    } catch (Exception e) { Console.WriteLine("FAILED: " + e.Message); rc = 2; }
    finally {
      Action<Action> t = x => { try { x(); } catch (Exception e) { Console.WriteLine("  cleanup: " + e.Message); } };
      t(() => Wr(TX + 0x400, 0x14));
      if (asm) { t(() => Apr("pause", 7, ASMP, ASMP, 0x10BD3)); t(() => Apr("close", 7, ASMP, ASMP, 0x10BCD)); }
      if (copp >= 0) t(() => Apr("device close", 8, PORT, (uint)copp, 0x10327)); if (port) t(() => Apr("port stop", 4, 0, 0, 0x100E6, PORT));
      t(() => Wr(TX + 0x400, 0x04)); t(() => Wr(TX + 0x100, 0)); t(() => Wr(TX + 0x104, 0));
      if (codec) { t(() => CWr(0x130, 0)); t(() => Wr(VA + 0x1164, 0)); t(() => CUp(0x300E, 0x80, 0)); t(() => CUp(0x300F, 0x80, 0)); t(() => CUp(0x3010, 0x80, 0)); t(() => CWr(0x3022, 0x22)); t(() => CUp(0x3408, 0x18, 0)); t(() => CUp(0x3409, 0xF0, 0)); }
      if (ring >= 0) t(() => Buf(3, (uint)ring, 0, 0, 0)); if (pos >= 0) t(() => Buf(3, (uint)pos, 0, 0, 0));
      Console.WriteLine("microphone off");
    } return rc; } }
