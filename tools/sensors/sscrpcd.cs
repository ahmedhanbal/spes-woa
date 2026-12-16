// User-mode FastRPC reverse-RPC listener for ADSP sensorspd on Redmi Note 11 (spes / SM6225).
// Attaches to SENSORS_PD (pd=2) over SpesAudio's fastrpcglink-apps-dsp GLINK channel using
// apps SMMU SID 0x1C3 (compute-cb@3) and serves sensor configs/registry from C:\ProgramData\spes\sensors\.
// Usage: sscrpcd.exe [-v] [rootdir]
using System;
using System.Collections.Generic;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using Microsoft.Win32;

class Sscrpcd {
    const uint GENERIC_READ = 0x80000000u, GENERIC_WRITE = 0x40000000u, OPEN_EXISTING = 3;
    const uint IOCTL_MMIO = 0x8A5D200Cu;
    const uint IOCTL_BUF  = 0x8A5D2014u;
    const uint IOCTL_FRPC_SEND = 0x8A5D202Cu;
    const uint IOCTL_FRPC_RECV = 0x8A5D2030u;

    const ulong SMMU_BASE = 0x0C600000UL;
    const uint  FASTRPC_SID = 0x1C3u;
    const ulong FASTRPC_SID_REG = 3UL;           // compute-cb@3 in sm6115.dtsi / spes.dts
    const uint  SENSORS_PD = 2u;
    const uint  AEE_EFAILED = 1u;
    const uint  AEE_EUNSUPPORTED = 0x14u;

    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern IntPtr CreateFile(string name, uint acc, uint share, IntPtr sa, uint disp, uint flags, IntPtr tmpl);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool DeviceIoControl(IntPtr h, uint code, byte[] inb, int inl, byte[] outb, int outl, out int ret, IntPtr ov);
    [DllImport("kernel32.dll")]
    static extern bool CloseHandle(IntPtr h);
    [DllImport("winmm.dll")]
    static extern uint timeBeginPeriod(uint uPeriod);
    [DllImport("winmm.dll")]
    static extern uint timeEndPeriod(uint uPeriod);

    static IntPtr gDev;
    static int gClientId;
    static uint gBufId;
    static ulong gBufPa, gDmaBase;
    static uint gBufSize = 262144;
    static uint gSeq = 0;
    static string gRoot = @"C:\ProgramData\spes\sensors";
    static bool gVerbose = false;

    static uint MmRd(ulong pa) {
        byte[] b = new byte[272];
        BitConverter.GetBytes(0u).CopyTo(b, 0);
        BitConverter.GetBytes(1u).CopyTo(b, 4);
        BitConverter.GetBytes(pa).CopyTo(b, 8);
        int got;
        if (!DeviceIoControl(gDev, IOCTL_MMIO, b, b.Length, b, b.Length, out got, IntPtr.Zero))
            throw new Exception("MMIO rd 0x" + pa.ToString("X") + " err=" + Marshal.GetLastWin32Error());
        return BitConverter.ToUInt32(b, 16);
    }

    static void MmWr(ulong pa, uint val) {
        byte[] b = new byte[272];
        BitConverter.GetBytes(1u).CopyTo(b, 0);
        BitConverter.GetBytes(1u).CopyTo(b, 4);
        BitConverter.GetBytes(pa).CopyTo(b, 8);
        BitConverter.GetBytes(val).CopyTo(b, 16);
        int got;
        if (!DeviceIoControl(gDev, IOCTL_MMIO, b, b.Length, b, b.Length, out got, IntPtr.Zero))
            throw new Exception("MMIO wr 0x" + pa.ToString("X") + " err=" + Marshal.GetLastWin32Error());
    }

    static void SmmuMapSid(uint sid) {
        uint id0 = MmRd(SMMU_BASE + 0x20);
        uint id1 = MmRd(SMMU_BASE + 0x24);
        uint nsmr = id0 & 0xFFu;
        uint ncb = id1 & 0xFFu;
        uint psize = ((id1 & 0x80000000u) != 0) ? 0x10000u : 0x1000u;
        uint npage = 1u << ((int)((id1 >> 28) & 7u) + 1);
        uint slot = 0xFFFFFFFFu, cb = 0xFFFFFFFFu;
        ulong used = 0;
        ulong gr1 = SMMU_BASE + psize;

        for (uint i = 0; i < nsmr && i < 128; i++) {
            uint smr = MmRd(SMMU_BASE + 0x800 + 4 * i);
            uint s2  = MmRd(SMMU_BASE + 0xC00 + 4 * i);
            if ((smr >> 31) != 0 && (smr & 0xFFFFu) == sid) return;
            if ((smr >> 31) == 0 && slot == 0xFFFFFFFFu) slot = i;
            if ((smr >> 31) != 0 && ((s2 >> 16) & 3u) == 0) used |= 1UL << (int)(s2 & 0x3Fu);
        }
        for (uint i = 4; i < ncb && i < 64; i++) {
            if ((used & (1UL << (int)i)) == 0) { cb = i; break; }
        }
        if (slot == 0xFFFFFFFFu || cb == 0xFFFFFFFFu) throw new Exception("smmu: no free SMR/CB");

        ulong cbp = SMMU_BASE + (ulong)(npage + cb) * psize;
        MmWr(cbp + 0x58, 0xFFFFFFFFu);
        MmWr(cbp + 0x20, 0); MmWr(cbp + 0x24, 0); MmWr(cbp + 0x30, 0);
        MmWr(cbp + 0x10, 0); MmWr(cbp + 0x38, 0); MmWr(cbp + 0x3C, 0);
        MmWr(gr1 + 0x800 + 4 * cb, 1u);
        MmWr(gr1 + 4 * cb, 0x1F000u);
        MmWr(cbp, 0xE0u);
        MmWr(SMMU_BASE + 0xC00 + 4 * slot, cb);
        MmWr(SMMU_BASE + 0x800 + 4 * slot, 0x80000000u | sid);
        MmWr(SMMU_BASE + 0x70, 0);
    }

    static void AllocBuf(uint sz) {
        byte[] b = new byte[24];
        BitConverter.GetBytes(0u).CopyTo(b, 0);
        BitConverter.GetBytes(sz).CopyTo(b, 12);
        int got;
        if (!DeviceIoControl(gDev, IOCTL_BUF, b, b.Length, b, b.Length, out got, IntPtr.Zero))
            throw new Exception("BUF alloc err=" + Marshal.GetLastWin32Error());
        gBufId = BitConverter.ToUInt32(b, 4);
        gBufSize = BitConverter.ToUInt32(b, 12);
        gBufPa = BitConverter.ToUInt64(b, 16);
        gDmaBase = (FASTRPC_SID_REG << 32) | gBufPa;
    }

    static void FreeBuf() {
        byte[] b = new byte[24];
        BitConverter.GetBytes(3u).CopyTo(b, 0);
        BitConverter.GetBytes(gBufId).CopyTo(b, 4);
        int got;
        DeviceIoControl(gDev, IOCTL_BUF, b, b.Length, b, b.Length, out got, IntPtr.Zero);
    }

    static void WriteBuf(uint off, byte[] data, int len) {
        byte[] b = new byte[24 + len];
        BitConverter.GetBytes(1u).CopyTo(b, 0);
        BitConverter.GetBytes(gBufId).CopyTo(b, 4);
        BitConverter.GetBytes(off).CopyTo(b, 8);
        BitConverter.GetBytes((uint)len).CopyTo(b, 12);
        Buffer.BlockCopy(data, 0, b, 24, len);
        int got;
        if (!DeviceIoControl(gDev, IOCTL_BUF, b, b.Length, b, 24, out got, IntPtr.Zero))
            throw new Exception("BUF write err=" + Marshal.GetLastWin32Error());
    }

    static byte[] ReadBuf(uint off, int len) {
        if (len == 0) return new byte[0];
        byte[] inb = new byte[24];
        BitConverter.GetBytes(2u).CopyTo(inb, 0);
        BitConverter.GetBytes(gBufId).CopyTo(inb, 4);
        BitConverter.GetBytes(off).CopyTo(inb, 8);
        BitConverter.GetBytes((uint)len).CopyTo(inb, 12);
        byte[] outb = new byte[24 + len];
        int got;
        if (!DeviceIoControl(gDev, IOCTL_BUF, inb, inb.Length, outb, outb.Length, out got, IntPtr.Zero))
            throw new Exception("BUF read err=" + Marshal.GetLastWin32Error());
        byte[] res = new byte[len];
        Buffer.BlockCopy(outb, 24, res, 0, len);
        return res;
    }

    static uint Sc(uint method, uint inb, uint outb) {
        return ((method & 0x1Fu) << 24) | ((inb & 0xFFu) << 16) | ((outb & 0xFFu) << 8);
    }

    static int Align(int v, int a) { return (v + a - 1) & ~(a - 1); }

    static int FastRpcInvoke(bool kernel, uint handle, uint sc, byte[][] inbufs, int[] outLens, out byte[][] outbufs, int timeoutMs) {
        int nIn = (int)((sc >> 16) & 0xFFu);
        int nOut = (int)((sc >> 8) & 0xFFu);
        int nScalars = nIn + nOut;
        int metalen = 40 * nScalars + 8 * 16 + 4 * 64 + 4;
        int off = Align(metalen, 128);
        int[] argOff = new int[nScalars];
        int[] argLen = new int[nScalars];

        for (int i = 0; i < nScalars; i++) {
            int len = (i < nIn) ? (inbufs[i] != null ? inbufs[i].Length : 0) : outLens[i - nIn];
            argLen[i] = len;
            if (len > 0) {
                off = Align(off, 128);
                argOff[i] = off;
                off += len;
            }
        }
        int pktSize = Align(Math.Max(off, 4096), 4096);
        if (pktSize > gBufSize) throw new Exception("pktSize too large: " + pktSize);

        byte[] pkt = new byte[pktSize];
        int listOff = 16 * nScalars;
        int pageOff = listOff + 8 * nScalars;

        for (int i = 0; i < nScalars; i++) {
            int len = argLen[i];
            ulong pv = len > 0 ? (gDmaBase + (ulong)argOff[i]) : 0UL;
            BitConverter.GetBytes(pv).CopyTo(pkt, i * 16);
            BitConverter.GetBytes((ulong)len).CopyTo(pkt, i * 16 + 8);
            BitConverter.GetBytes(len > 0 ? 1u : 0u).CopyTo(pkt, listOff + i * 8);
            BitConverter.GetBytes((uint)i).CopyTo(pkt, listOff + i * 8 + 4);
            if (len > 0) {
                ulong paddr = (gDmaBase + (ulong)argOff[i]) & ~0xFFFUL;
                int pgStart = argOff[i] >> 12;
                int pgEnd = (argOff[i] + len - 1) >> 12;
                ulong psize = (ulong)(pgEnd - pgStart + 1) * 4096UL;
                BitConverter.GetBytes(paddr).CopyTo(pkt, pageOff + i * 16);
                BitConverter.GetBytes(psize).CopyTo(pkt, pageOff + i * 16 + 8);
                if (i < nIn) Buffer.BlockCopy(inbufs[i], 0, pkt, argOff[i], len);
            }
        }

        WriteBuf(0, pkt, pktSize);

        gSeq++;
        ulong ctx = ((ulong)gSeq << 16) | (1UL << 8) | SENSORS_PD;
        byte[] msg = new byte[40];
        BitConverter.GetBytes(kernel ? 0 : gClientId).CopyTo(msg, 0);
        BitConverter.GetBytes(gClientId).CopyTo(msg, 4);
        BitConverter.GetBytes(ctx).CopyTo(msg, 8);
        BitConverter.GetBytes(handle).CopyTo(msg, 16);
        BitConverter.GetBytes(sc).CopyTo(msg, 20);
        BitConverter.GetBytes(gDmaBase).CopyTo(msg, 24);
        BitConverter.GetBytes((ulong)pktSize).CopyTo(msg, 32);

        int got;
        if (!DeviceIoControl(gDev, IOCTL_FRPC_SEND, msg, msg.Length, null, 0, out got, IntPtr.Zero))
            throw new Exception("FRPC_SEND err=" + Marshal.GetLastWin32Error());

        byte[] rsp = new byte[256];
        int deadline = Environment.TickCount + timeoutMs;
        int idle = 0;
        while (timeoutMs < 0 || Environment.TickCount < deadline) {
            if (DeviceIoControl(gDev, IOCTL_FRPC_RECV, null, 0, rsp, rsp.Length, out got, IntPtr.Zero) && got >= 12) {
                ulong rctx = BitConverter.ToUInt64(rsp, 0);
                int rval = BitConverter.ToInt32(rsp, 8);
                if (rctx == 0xABCDABCDUL || rctx != ctx) continue;
                outbufs = new byte[nOut][];
                for (int j = 0; j < nOut; j++) outbufs[j] = ReadBuf((uint)argOff[nIn + j], outLens[j]);
                return rval;
            }
            idle++;
            if (idle < 15) Thread.SpinWait(50);
            else if (idle < 400) Thread.Sleep(1);
            else Thread.Sleep(25);
        }
        outbufs = null;
        throw new TimeoutException(string.Format("FastRPC timeout handle={0} sc=0x{1:X8}", handle, sc));
    }

    static byte[][] DecodeInbufs(uint sc, byte[] raw, int rawLen) {
        int nIn = (int)((sc >> 16) & 0xFFu);
        byte[][] res = new byte[nIn][];
        int off = 0;
        for (int i = 0; i < nIn; i++) {
            int sz = (int)BitConverter.ToUInt32(raw, off);
            off += 4;
            if (sz > 0) {
                if ((off & 7) != 0) off += 8 - (off & 7);
                res[i] = new byte[sz];
                Buffer.BlockCopy(raw, off, res[i], 0, sz);
                off += sz;
            } else res[i] = new byte[0];
        }
        return res;
    }

    static byte[] EncodeOutbufs(List<byte[]> outs) {
        if (outs == null || outs.Count == 0) return new byte[0];
        int total = 0;
        foreach (var o in outs) {
            total += 4;
            if (o.Length > 0) { if ((total & 7) != 0) total += 8 - (total & 7); total += o.Length; }
        }
        byte[] buf = new byte[total];
        int off = 0;
        foreach (var o in outs) {
            BitConverter.GetBytes((uint)o.Length).CopyTo(buf, off);
            off += 4;
            if (o.Length > 0) {
                if ((off & 7) != 0) off += 8 - (off & 7);
                Buffer.BlockCopy(o, 0, buf, off, o.Length);
                off += o.Length;
            }
        }
        return buf;
    }

    static string MapPath(string unixPath, string envVar) {
        if (unixPath == null) return null;
        string p = unixPath.TrimEnd('\0').Replace('\\', '/');
        while (p.Contains("//")) p = p.Replace("//", "/");

        if (!p.StartsWith("/")) {
            if (envVar == "ADSP_LIBRARY_PATH") {
                string c1 = Path.Combine(gRoot, "lib", p);
                if (File.Exists(c1)) return c1;
            }
            return Path.Combine(gRoot, p);
        }

        string[] prefixes = new string[] {
            "/vendor/etc/sensors/registry/config", "config",
            "/vendor/etc/sensors/config", "config",
            "/system/vendor/etc/sensors/config", "config",
            "/mnt/vendor/persist/sensors/registry/registry", "registry",
            "/persist/sensors/registry/registry", "registry",
            "/mnt/vendor/persist/sensors/registry/config", "config",
            "/mnt/vendor/persist/sensors/registry", "",
            "/persist/sensors/registry", "",
            "/mnt/vendor/persist/sensors", "",
            "/persist/sensors", "",
            "/vendor/etc/sensors", "",
            "/system/vendor/etc/sensors", "",
            "/sys/devices/soc0", "soc0",
            "/vendor/lib/rfsa/adsp", "lib",
            "/usr/lib/qcom/adsp", "lib",
        };
        for (int i = 0; i < prefixes.Length; i += 2) {
            string pre = prefixes[i];
            if (p == pre || p == pre + "/") return prefixes[i + 1].Length == 0 ? gRoot : Path.Combine(gRoot, prefixes[i + 1]);
            if (p.StartsWith(pre + "/")) {
                string rel = p.Substring(pre.Length + 1).Replace('/', '\\');
                return prefixes[i + 1].Length == 0 ? Path.Combine(gRoot, rel) : Path.Combine(gRoot, prefixes[i + 1], rel);
            }
        }
        return null;
    }

    static Dictionary<uint, FileStream> gFiles = new Dictionary<uint, FileStream>();
    static uint gNextFd = 10;
    class DirState { public string[] Entries; public int Idx; }
    static Dictionary<ulong, DirState> gDirs = new Dictionary<ulong, DirState>();
    static ulong gNextDir = 100;

    static string CStr(byte[] b) {
        if (b == null || b.Length == 0) return "";
        int n = b.Length; while (n > 0 && b[n - 1] == 0) n--;
        return Encoding.ASCII.GetString(b, 0, n);
    }

    static uint OpenFileHelper(string host, string mode, out uint fd) {
        fd = 0;
        if (host == null) return AEE_EFAILED;
        bool write = mode.Contains("w") || mode.Contains("a") || mode.Contains("+");
        try {
            if (write) {
                string dir = Path.GetDirectoryName(host);
                if (!string.IsNullOrEmpty(dir)) Directory.CreateDirectory(dir);
                FileMode fm = mode.Contains("a") ? FileMode.Append : (mode.Contains("w") ? FileMode.Create : FileMode.OpenOrCreate);
                gFiles[fd = gNextFd++] = new FileStream(host, fm, FileAccess.ReadWrite, FileShare.ReadWrite);
                return 0;
            } else if (File.Exists(host)) {
                gFiles[fd = gNextFd++] = new FileStream(host, FileMode.Open, FileAccess.Read, FileShare.ReadWrite);
                return 0;
            }
        } catch {}
        return AEE_EFAILED;
    }

    static uint HandleReverseRpc(uint rhandle, uint rsc, byte[][] inb, out List<byte[]> outs) {
        outs = new List<byte[]>();
        uint method = (rsc >> 24) & 0x1Fu;
        int nIn = (int)((rsc >> 16) & 0xFFu);
        int nOut = (int)((rsc >> 8) & 0xFFu);
        int primOff = 0;
        if (method == 31 && nIn > 0 && inb[0].Length >= 4) {
            method = BitConverter.ToUInt32(inb[0], 0);
            primOff = 4;
        }

        if (rhandle == 0) {
            if (method == 0) {
                uint outlen = BitConverter.ToUInt32(inb[0], 4);
                string name = CStr(inb[1]);
                uint ohdl = (name == "apps_std") ? 1u : 0u;
                uint rc = (ohdl != 0) ? 0u : 0xFFFFFFFBu;
                byte[] o0 = new byte[8];
                BitConverter.GetBytes(ohdl).CopyTo(o0, 0);
                BitConverter.GetBytes(rc).CopyTo(o0, 4);
                outs.Add(o0); outs.Add(new byte[outlen]);
                return rc;
            }
            if (method == 1) {
                uint outlen = inb[0].Length >= 8 ? BitConverter.ToUInt32(inb[0], 4) : 0;
                outs.Add(new byte[4]); if (nOut >= 2) outs.Add(new byte[outlen]);
                return 0;
            }
            return AEE_EUNSUPPORTED;
        }

        if (rhandle == 1) {
            switch (method) {
                case 0: {
                    uint fd; uint rc = OpenFileHelper(MapPath(CStr(inb[1]), null), CStr(inb[2]), out fd);
                    if (gVerbose) Console.WriteLine("fopen {0} -> {1}", CStr(inb[1]), rc);
                    outs.Add(BitConverter.GetBytes(fd)); return rc;
                }
                case 2: { uint fd = BitConverter.ToUInt32(inb[0], primOff); if (gFiles.ContainsKey(fd)) gFiles[fd].Flush(); if (nOut > 0) outs.Add(new byte[4]); return 0; }
                case 3: { uint fd = BitConverter.ToUInt32(inb[0], primOff); if (gFiles.ContainsKey(fd)) { gFiles[fd].Close(); gFiles.Remove(fd); } return 0; }
                case 4: {
                    uint fd = BitConverter.ToUInt32(inb[0], primOff);
                    int want = (int)BitConverter.ToUInt32(inb[0], primOff + 4);
                    byte[] data = new byte[want]; int got = 0; uint eof = 1, rc = AEE_EFAILED;
                    if (gFiles.ContainsKey(fd)) { got = gFiles[fd].Read(data, 0, want); eof = (got < want) ? 1u : 0u; rc = 0; }
                    byte[] o0 = new byte[8]; BitConverter.GetBytes((uint)got).CopyTo(o0, 0); BitConverter.GetBytes(eof).CopyTo(o0, 4);
                    outs.Add(o0); outs.Add(data); return rc;
                }
                case 5: {
                    uint fd = BitConverter.ToUInt32(inb[0], primOff);
                    byte[] data = inb.Length > 1 ? inb[1] : new byte[0];
                    uint rc = AEE_EFAILED, wr = 0;
                    if (gFiles.ContainsKey(fd)) { gFiles[fd].Write(data, 0, data.Length); wr = (uint)data.Length; rc = 0; }
                    byte[] o0 = new byte[8]; BitConverter.GetBytes(wr).CopyTo(o0, 0);
                    outs.Add(o0); return rc;
                }
                case 8: { uint fd = BitConverter.ToUInt32(inb[0], primOff); outs.Add(BitConverter.GetBytes(gFiles.ContainsKey(fd) ? (uint)gFiles[fd].Position : 0u)); return gFiles.ContainsKey(fd) ? 0u : AEE_EFAILED; }
                case 9: {
                    uint fd = BitConverter.ToUInt32(inb[0], primOff);
                    int off = BitConverter.ToInt32(inb[0], primOff + 4);
                    uint wh = BitConverter.ToUInt32(inb[0], primOff + 8);
                    if (!gFiles.ContainsKey(fd)) return AEE_EFAILED;
                    gFiles[fd].Seek(off, wh == 0 ? SeekOrigin.Begin : (wh == 1 ? SeekOrigin.Current : SeekOrigin.End));
                    return 0;
                }
                case 10: { uint fd = BitConverter.ToUInt32(inb[0], primOff); if (!gFiles.ContainsKey(fd)) return AEE_EFAILED; gFiles[fd].Seek(0, SeekOrigin.Begin); return 0; }
                case 11: { uint fd = BitConverter.ToUInt32(inb[0], primOff); if (!gFiles.ContainsKey(fd)) { outs.Add(BitConverter.GetBytes(1u)); return AEE_EFAILED; } outs.Add(BitConverter.GetBytes(gFiles[fd].Position >= gFiles[fd].Length ? 1u : 0u)); return 0; }
                case 15: { uint fd = BitConverter.ToUInt32(inb[0], primOff); outs.Add(BitConverter.GetBytes(gFiles.ContainsKey(fd) ? (ulong)gFiles[fd].Length : 0UL)); return gFiles.ContainsKey(fd) ? 0u : AEE_EFAILED; }
                case 16: {
                    int cap = inb[0].Length >= primOff + 8 ? (int)BitConverter.ToUInt32(inb[0], primOff + 4) : 0;
                    string k = CStr(inb[1]);
                    string v = (k == "ro.boot.lcmtype") ? "dsi_panel_c3q_45_02_0c_fhdp_video_display" : (k == "ADSP_LIBRARY_PATH" ? "/vendor/lib/rfsa/adsp" : null);
                    byte[] ob = new byte[cap];
                    if (v != null) { byte[] vb = Encoding.ASCII.GetBytes(v + "\0"); Buffer.BlockCopy(vb, 0, ob, 0, Math.Min(vb.Length, cap)); outs.Add(BitConverter.GetBytes((uint)vb.Length)); if (nOut >= 2) outs.Add(ob); return 0; }
                    outs.Add(BitConverter.GetBytes(0u)); if (nOut >= 2) outs.Add(ob); return AEE_EFAILED;
                }
                case 19: {
                    uint fd; uint rc = OpenFileHelper(MapPath(CStr(inb[3]), CStr(inb[1])), CStr(inb[4]), out fd);
                    if (gVerbose) Console.WriteLine("fopen_env {0} ({1}) -> {2}", CStr(inb[3]), CStr(inb[4]), rc);
                    outs.Add(BitConverter.GetBytes(fd)); return rc;
                }
                case 21: {
                    uint fd = BitConverter.ToUInt32(inb[0], primOff);
                    int cap = (int)BitConverter.ToUInt32(inb[0], primOff + 4);
                    byte[] ob = new byte[cap]; uint eof = 1, rc = AEE_EFAILED;
                    if (gFiles.ContainsKey(fd)) {
                        var fs = gFiles[fd]; int pos = 0;
                        while (pos + 1 < cap) { int ch = fs.ReadByte(); if (ch < 0) { eof = 1; break; } ob[pos++] = (byte)ch; eof = 0; if (ch == '\n') break; }
                        if (pos < cap) ob[pos] = 0; rc = 0;
                    }
                    outs.Add(BitConverter.GetBytes(eof)); outs.Add(ob); return rc;
                }
                case 23: { uint fd = BitConverter.ToUInt32(inb[0], primOff); if (gFiles.ContainsKey(fd)) gFiles[fd].Flush(); return 0; }
                case 24: { string host = MapPath(CStr(inb[1]), null); if (host != null && File.Exists(host)) { File.Delete(host); return 0; } return AEE_EFAILED; }
                case 26: {
                    string host = MapPath(CStr(inb[1]), null); ulong dh = 0; uint rc = AEE_EFAILED;
                    if (host != null && Directory.Exists(host)) {
                        var list = new List<string>();
                        foreach (var d in Directory.GetDirectories(host)) list.Add(Path.GetFileName(d));
                        foreach (var f in Directory.GetFiles(host)) list.Add(Path.GetFileName(f));
                        gDirs[dh = gNextDir++] = new DirState { Entries = list.ToArray(), Idx = 0 }; rc = 0;
                    }
                    outs.Add(BitConverter.GetBytes(dh)); return rc;
                }
                case 27: { gDirs.Remove(BitConverter.ToUInt64(inb[0], primOff)); return 0; }
                case 28: {
                    ulong dh = BitConverter.ToUInt64(inb[0], primOff); byte[] o0 = new byte[264];
                    if (!gDirs.ContainsKey(dh)) { BitConverter.GetBytes(1u).CopyTo(o0, 260); outs.Add(o0); return AEE_EFAILED; }
                    var st = gDirs[dh];
                    if (st.Idx < st.Entries.Length) {
                        byte[] eb = Encoding.ASCII.GetBytes(st.Entries[st.Idx++]);
                        Buffer.BlockCopy(eb, 0, o0, 4, Math.Min(eb.Length, 255));
                    } else BitConverter.GetBytes(1u).CopyTo(o0, 260);
                    outs.Add(o0); return 0;
                }
                case 29: { string host = MapPath(CStr(inb[1]), null); if (host != null) { Directory.CreateDirectory(host); return 0; } return AEE_EFAILED; }
                case 31: {
                    string host = MapPath(CStr(inb[1]), null); byte[] o0 = new byte[96]; uint rc = AEE_EFAILED;
                    if (host != null && (File.Exists(host) || Directory.Exists(host))) {
                        bool isDir = Directory.Exists(host);
                        BitConverter.GetBytes(1UL).CopyTo(o0, 8); BitConverter.GetBytes(1UL).CopyTo(o0, 16);
                        BitConverter.GetBytes(isDir ? 0x41EDu : 0x81A4u).CopyTo(o0, 24);
                        BitConverter.GetBytes(1u).CopyTo(o0, 28);
                        BitConverter.GetBytes(isDir ? 4096UL : (ulong)new FileInfo(host).Length).CopyTo(o0, 40);
                        rc = 0;
                    }
                    outs.Add(o0); return rc;
                }
                case 33: {
                    string oldHost = MapPath(CStr(inb[1]), null), newHost = MapPath(CStr(inb[2]), null);
                    if (oldHost != null && newHost != null && File.Exists(oldHost)) {
                        try {
                            string dir = Path.GetDirectoryName(newHost);
                            if (!string.IsNullOrEmpty(dir)) Directory.CreateDirectory(dir);
                            if (File.Exists(newHost)) File.Delete(newHost);
                            File.Move(oldHost, newHost);
                            return 0;
                        } catch {}
                    }
                    return AEE_EFAILED;
                }
            }
        }
        return AEE_EUNSUPPORTED;
    }

    static int Main(string[] args) {
        gClientId = System.Diagnostics.Process.GetCurrentProcess().Id;
        foreach (var a in args) {
            if (a == "-v") gVerbose = true;
            else if (!a.StartsWith("-")) gRoot = a;
        }

        // Wait up to 90s after boot for \\.\SpesAudio to come online
        gDev = new IntPtr(-1);
        for (int tries = 0; tries < 90; tries++) {
            gDev = CreateFile(@"\\.\SpesAudio", GENERIC_READ | GENERIC_WRITE, 0, IntPtr.Zero, OPEN_EXISTING, 0, IntPtr.Zero);
            if (gDev != new IntPtr(-1)) break;
            Thread.Sleep(1000);
        }
        if (gDev == new IntPtr(-1)) return 1;

        timeBeginPeriod(1);
        try {
            SmmuMapSid(FASTRPC_SID);
            AllocBuf(gBufSize);

            // Retry INIT_ATTACH until ADSP GLINK fastrpcglink-apps-dsp is UP (up to 60s on cold boot)
            byte[][] outb = null;
            int rv = -1;
            for (int tries = 0; tries < 30; tries++) {
                byte[] tmp = new byte[256]; int got;
                while (DeviceIoControl(gDev, IOCTL_FRPC_RECV, null, 0, tmp, tmp.Length, out got, IntPtr.Zero) && got > 0) {}
                try {
                    rv = FastRpcInvoke(true, 1u, Sc(0, 1, 0), new byte[][] { BitConverter.GetBytes(gClientId) }, new int[0], out outb, 2000);
                    if (rv == 0) break;
                } catch (TimeoutException) {}
                Thread.Sleep(1000);
            }
            if (rv != 0) return 2;

            byte[] nameBytes = Encoding.ASCII.GetBytes("adsp_default_listener\0");
            byte[] openIn0 = new byte[8];
            BitConverter.GetBytes((uint)nameBytes.Length).CopyTo(openIn0, 0);
            BitConverter.GetBytes(256u).CopyTo(openIn0, 4);
            rv = FastRpcInvoke(false, 0u, Sc(0, 2, 2), new byte[][] { openIn0, nameBytes }, new int[] { 8, 256 }, out outb, 5000);
            uint defHdl = BitConverter.ToUInt32(outb[0], 0);
            uint dlerr = BitConverter.ToUInt32(outb[0], 4);
            if (rv != 0 || dlerr != 0) return 3;

            FastRpcInvoke(false, defHdl, Sc(0, 0, 0), new byte[0][], new int[0], out outb, 5000);
            byte[] closeIn0 = new byte[8]; BitConverter.GetBytes(defHdl).CopyTo(closeIn0, 0);
            FastRpcInvoke(false, 0u, Sc(1, 1, 2), new byte[][] { closeIn0 }, new int[] { 4, 0 }, out outb, 5000);

            rv = FastRpcInvoke(false, 3u, Sc(3, 0, 0), new byte[0][], new int[0], out outb, 5000);
            if (rv != 0) return 4;

            uint prevRctx = 0, prevRes = 0xFFFFFFFFu;
            byte[] prevOut = new byte[0];
            int inCap = 4096;

            while (true) {
                byte[] nextIn0 = new byte[16];
                BitConverter.GetBytes(prevRctx).CopyTo(nextIn0, 0);
                BitConverter.GetBytes(prevRes).CopyTo(nextIn0, 4);
                BitConverter.GetBytes((uint)prevOut.Length).CopyTo(nextIn0, 8);
                BitConverter.GetBytes((uint)inCap).CopyTo(nextIn0, 12);

                rv = FastRpcInvoke(false, 3u, Sc(4, 2, 2), new byte[][] { nextIn0, prevOut }, new int[] { 16, inCap }, out outb, -1);
                if (rv != 0) break;

                uint rctx = BitConverter.ToUInt32(outb[0], 0);
                uint rhandle = BitConverter.ToUInt32(outb[0], 4);
                uint rsc = BitConverter.ToUInt32(outb[0], 8);
                int inLen = Math.Min((int)BitConverter.ToUInt32(outb[0], 12), inCap);
                byte[][] dec = DecodeInbufs(rsc, outb[1], inLen);
                List<byte[]> respOuts;
                prevRes = HandleReverseRpc(rhandle, rsc, dec, out respOuts);
                prevRctx = rctx;
                prevOut = EncodeOutbufs(respOuts);
            }
            return 0;
        } finally {
            try { byte[][] dummy; FastRpcInvoke(true, 1u, Sc(1, 1, 0), new byte[][] { BitConverter.GetBytes(gClientId) }, new int[0], out dummy, 1000); } catch {}
            FreeBuf();
            CloseHandle(gDev);
            timeEndPeriod(1);
        }
    }
}
