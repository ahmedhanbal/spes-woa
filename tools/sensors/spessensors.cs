// Combined sensors helper for Redmi Note 11 (spes):
//  - Auto-brightness via ADSP ambient_light (on-change) -> WMI WmiMonitorBrightnessMethods
//  - Auto-rotation via ADSP accel (5 Hz, debounced gravity vector) -> SetDisplayConfig
// Runs as ONE process so it has exclusive access to SpesAudio's QRTR RX ring.
// Settings in HKCU\Software\Spes: AutoBrightness (DWORD, default 1), AutoRotate (DWORD, default 1).
// Usage:
//   spessensors.exe [log]
//   spessensors.exe toggle-bright
//   spessensors.exe toggle-rotate
//   spessensors.exe rotate <0|90|180|270>
using System;
using System.Collections.Generic;
using System.Drawing;
using System.IO;
using System.Management;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using System.Windows.Forms;
using Microsoft.Win32;
using Microsoft.Win32.SafeHandles;

class SpesSensors {
    const uint IOCTL_QRTR_LIST = (0x8A5Du << 16) | (0x808u << 2);
    const uint IOCTL_QRTR_SEND = (0x8A5Du << 16) | (0x809u << 2);
    const uint IOCTL_QRTR_RECV = (0x8A5Du << 16) | (0x80Au << 2);
    const uint PORT_SUID   = 0x5301u;
    const uint PORT_ALS    = 0x5310u;
    const uint PORT_ACCEL  = 0x5311u;

    const string REG_SUBKEY = @"Software\Spes";
    const string VAL_BRIGHT = "AutoBrightness";
    const string VAL_ROTATE = "AutoRotate";

    static bool GetSetting(string name, bool defVal) {
        try {
            using (var k = Registry.CurrentUser.OpenSubKey(REG_SUBKEY)) {
                if (k != null) {
                    object v = k.GetValue(name);
                    if (v is int) return ((int)v) != 0;
                }
            }
        } catch {}
        return defVal;
    }

    static void SetSetting(string name, bool on) {
        using (var k = Registry.CurrentUser.CreateSubKey(REG_SUBKEY)) {
            k.SetValue(name, on ? 1 : 0, RegistryValueKind.DWord);
        }
    }

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern SafeFileHandle CreateFile(string name, uint access, uint share, IntPtr sec, uint disp, uint flags, IntPtr tpl);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool DeviceIoControl(SafeFileHandle h, uint code, byte[] inBuf, int inLen, byte[] outBuf, int outLen, out int ret, IntPtr ovl);

    // Display rotation via Win32 CCD API (QueryDisplayConfig / SetDisplayConfig — same API as Windows 11 Settings)
    const uint QDC_ONLY_ACTIVE_PATHS = 2;
    const uint SDC_USE_SUPPLIED_DISPLAY_CONFIG = 0x00000020;
    const uint SDC_APPLY = 0x00000080;
    const uint SDC_ALLOW_CHANGES = 0x00000400;
    const uint SDC_SAVE_TO_DATABASE = 0x00000200;

    [StructLayout(LayoutKind.Sequential)] struct LUID { public uint Low; public int High; }
    [StructLayout(LayoutKind.Sequential)] struct RATIONAL { public uint Num, Den; }
    [StructLayout(LayoutKind.Sequential)] struct PATH_SOURCE_INFO { public LUID adapterId; public uint id, modeInfoIdx, statusFlags; }
    [StructLayout(LayoutKind.Sequential)] struct PATH_TARGET_INFO {
        public LUID adapterId; public uint id, modeInfoIdx, outputTechnology, rotation, scaling;
        public RATIONAL refreshRate; public uint scanLineOrdering; public int targetAvailable; public uint statusFlags;
    }
    [StructLayout(LayoutKind.Sequential)] struct PATH_INFO { public PATH_SOURCE_INFO sourceInfo; public PATH_TARGET_INFO targetInfo; public uint flags; }
    [StructLayout(LayoutKind.Sequential)] struct MODE_INFO {
        public uint infoType, id; public LUID adapterId;
        public uint d0, d1, d2, d3, d4, d5, d6, d7, d8, d9, d10, d11; // 48-byte union (sourceMode: d0=width, d1=height)
    }

    [DllImport("user32.dll")] static extern int GetDisplayConfigBufferSizes(uint flags, out uint nPaths, out uint nModes);
    [DllImport("user32.dll")] static extern int QueryDisplayConfig(uint flags, ref uint nPaths, [Out] PATH_INFO[] paths, ref uint nModes, [Out] MODE_INFO[] modes, IntPtr topoId);
    [DllImport("user32.dll")] static extern int SetDisplayConfig(uint nPaths, [In] PATH_INFO[] paths, uint nModes, [In] MODE_INFO[] modes, uint flags);

    static bool gLog = false;
    static string gLogFile = null;
    static void Log(string fmt, params object[] a) {
        if (!gLog) return;
        string line = DateTime.Now.ToString("HH:mm:ss.fff ") + string.Format(fmt, a);
        Console.WriteLine(line);
        Console.Out.Flush();
        if (gLogFile != null) { try { File.AppendAllText(gLogFile, line + "\r\n"); } catch {} }
    }

    // dmdo: 0=IDENTITY(1), 1=ROTATE90(2), 2=ROTATE180(3), 3=ROTATE270(4)
    static int SetOrientation(int dmdo) {
        uint wantRot = (uint)(dmdo + 1);
        uint nPaths, nModes;
        int rc = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, out nPaths, out nModes);
        if (rc != 0 || nPaths == 0) { Log("GetDisplayConfigBufferSizes rc={0} paths={1}", rc, nPaths); return rc != 0 ? rc : -1; }
        var paths = new PATH_INFO[nPaths];
        var modes = new MODE_INFO[nModes];
        rc = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, ref nPaths, paths, ref nModes, modes, IntPtr.Zero);
        if (rc != 0) { Log("QueryDisplayConfig rc={0}", rc); return rc; }
        uint curRot = paths[0].targetInfo.rotation;
        if (curRot == wantRot) return 0;
        bool curLand = (curRot == 2 || curRot == 4);
        bool newLand = (wantRot == 2 || wantRot == 4);
        paths[0].targetInfo.rotation = wantRot;
        uint sidx = paths[0].sourceInfo.modeInfoIdx;
        if (curLand != newLand && sidx < nModes && modes[sidx].infoType == 1) {
            uint tmp = modes[sidx].d0; modes[sidx].d0 = modes[sidx].d1; modes[sidx].d1 = tmp;
        }
        rc = SetDisplayConfig(nPaths, paths, nModes, modes, SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES | SDC_SAVE_TO_DATABASE);
        Log("SetDisplayConfig rot {0}->{1} ({2}x{3}) -> rc={4}", curRot, wantRot, sidx < nModes ? modes[sidx].d0 : 0, sidx < nModes ? modes[sidx].d1 : 0, rc);
        return rc;
    }

    static void ShowToast(string msg) {
        var f = new Form {
            FormBorderStyle = FormBorderStyle.None,
            StartPosition = FormStartPosition.Manual,
            TopMost = true,
            ShowInTaskbar = false,
            BackColor = Color.FromArgb(24, 24, 24),
            Opacity = 0.92,
            Width = 360,
            Height = 56
        };
        var wa = Screen.PrimaryScreen.WorkingArea;
        f.Location = new Point(wa.Left + (wa.Width - f.Width) / 2, wa.Top + 60);
        f.Controls.Add(new Label {
            Text = msg,
            ForeColor = Color.White,
            Font = new Font("Segoe UI", 12, FontStyle.Bold),
            Dock = DockStyle.Fill,
            TextAlign = ContentAlignment.MiddleCenter
        });
        var t = new System.Windows.Forms.Timer { Interval = 1300 };
        t.Tick += (s, e) => { t.Stop(); f.Close(); };
        f.Shown += (s, e) => t.Start();
        Application.Run(f);
    }

    // ---- Protobuf / QMI / QRTR helpers ----
    static void PutVarint(List<byte> b, ulong v) { while (v >= 0x80) { b.Add((byte)((v & 0x7F) | 0x80)); v >>= 7; } b.Add((byte)v); }
    static void PutTag(List<byte> b, int f, int wt) { PutVarint(b, (ulong)((f << 3) | wt)); }
    static void PutFix64(List<byte> b, int f, ulong v) { PutTag(b, f, 1); for (int i = 0; i < 8; i++) b.Add((byte)(v >> (8 * i))); }
    static void PutFix32(List<byte> b, int f, uint v) { PutTag(b, f, 5); for (int i = 0; i < 4; i++) b.Add((byte)(v >> (8 * i))); }
    static void PutBytes(List<byte> b, int f, byte[] d) { PutTag(b, f, 2); PutVarint(b, (ulong)d.Length); b.AddRange(d); }
    static void PutVar(List<byte> b, int f, ulong v) { PutTag(b, f, 0); PutVarint(b, v); }

    static byte[] BuildClientReq(ulong lo, ulong hi, uint msgId, byte[] innerPayload) {
        var stdReq = new List<byte>();
        if (innerPayload != null && innerPayload.Length > 0) PutBytes(stdReq, 2, innerPayload);
        var susp = new List<byte>(); PutVar(susp, 1, 1); PutVar(susp, 2, 0);
        var suid = new List<byte>(); PutFix64(suid, 1, lo); PutFix64(suid, 2, hi);
        var req = new List<byte>();
        PutBytes(req, 1, suid.ToArray());
        PutFix32(req, 2, msgId);
        PutBytes(req, 3, susp.ToArray());
        PutBytes(req, 4, stdReq.ToArray());
        return req.ToArray();
    }

    static byte[] WrapQmi(ushort txn, byte[] proto) {
        int tlvLen = proto.Length + 2, qmiLen = 3 + tlvLen;
        var q = new byte[7 + qmiLen];
        q[0] = 0; q[1] = (byte)txn; q[2] = (byte)(txn >> 8);
        q[3] = 0x20; q[4] = 0x00;
        q[5] = (byte)qmiLen; q[6] = (byte)(qmiLen >> 8);
        q[7] = 1; q[8] = (byte)tlvLen; q[9] = (byte)(tlvLen >> 8);
        q[10] = (byte)proto.Length; q[11] = (byte)(proto.Length >> 8);
        Buffer.BlockCopy(proto, 0, q, 12, proto.Length);
        return q;
    }

    static void SendQrtr(SafeFileHandle h, uint sp, uint dn, uint dp, byte[] d) {
        var b = new byte[20 + d.Length];
        BitConverter.GetBytes(1u).CopyTo(b, 0); BitConverter.GetBytes(sp).CopyTo(b, 4);
        BitConverter.GetBytes(dn).CopyTo(b, 8); BitConverter.GetBytes(dp).CopyTo(b, 12);
        BitConverter.GetBytes((uint)d.Length).CopyTo(b, 16);
        Buffer.BlockCopy(d, 0, b, 20, d.Length);
        int ret; DeviceIoControl(h, IOCTL_QRTR_SEND, b, b.Length, null, 0, out ret, IntPtr.Zero);
    }

    static byte[] RecvQrtr(SafeFileHandle h, out uint dp) {
        dp = 0; var b = new byte[20 + 6144]; int ret;
        if (!DeviceIoControl(h, IOCTL_QRTR_RECV, null, 0, b, b.Length, out ret, IntPtr.Zero) || ret < 20) return null;
        dp = BitConverter.ToUInt32(b, 12);
        int len = Math.Min((int)BitConverter.ToUInt32(b, 16), ret - 20);
        var d = new byte[len]; Buffer.BlockCopy(b, 20, d, 0, len); return d;
    }

    static ulong ReadVarint(byte[] d, ref int p, int end) {
        ulong v = 0; int sh = 0;
        while (p < end) { byte c = d[p++]; v |= (ulong)(c & 0x7F) << sh; if ((c & 0x80) == 0) break; sh += 7; }
        return v;
    }

    static byte[] ExtractIndProto(byte[] q) {
        if (q == null || q.Length < 7 || q[0] != 4) return null;
        int o = 7;
        while (o + 3 <= q.Length) {
            byte t = q[o]; ushort tl = BitConverter.ToUInt16(q, o + 1);
            if (o + 3 + tl > q.Length) break;
            if (t == 2 && tl >= 2) {
                int plen = BitConverter.ToUInt16(q, o + 3);
                if (plen <= tl - 2) { var r = new byte[plen]; Buffer.BlockCopy(q, o + 5, r, 0, plen); return r; }
            }
            o += 3 + tl;
        }
        return null;
    }

    static List<Tuple<uint, byte[]>> ParseEvents(byte[] proto) {
        var res = new List<Tuple<uint, byte[]>>();
        int p = 0, end = proto.Length;
        while (p < end) {
            ulong tag = ReadVarint(proto, ref p, end); int fn = (int)(tag >> 3), wt = (int)(tag & 7);
            if (wt == 0) ReadVarint(proto, ref p, end);
            else if (wt == 1) p += 8; else if (wt == 5) p += 4;
            else if (wt == 2) {
                int l = (int)ReadVarint(proto, ref p, end); if (p + l > end) break;
                if (fn == 2) {
                    int ep = p, eend = p + l; uint mid = 0; byte[] pay = null;
                    while (ep < eend) {
                        ulong et = ReadVarint(proto, ref ep, eend); int ef = (int)(et >> 3), ew = (int)(et & 7);
                        if (ew == 0) ReadVarint(proto, ref ep, eend);
                        else if (ew == 1) ep += 8;
                        else if (ew == 5) { uint v = BitConverter.ToUInt32(proto, ep); ep += 4; if (ef == 1) mid = v; }
                        else if (ew == 2) { int el = (int)ReadVarint(proto, ref ep, eend); if (ep + el > eend) break; if (ef == 3) { pay = new byte[el]; Buffer.BlockCopy(proto, ep, pay, 0, el); } ep += el; }
                        else break;
                    }
                    if (pay != null) res.Add(Tuple.Create(mid, pay));
                }
                p += l;
            } else break;
        }
        return res;
    }

    static List<ulong[]> ParseSuids(byte[] pay) {
        var res = new List<ulong[]>(); int p = 0, end = pay.Length;
        while (p < end) {
            ulong tag = ReadVarint(pay, ref p, end); int fn = (int)(tag >> 3), wt = (int)(tag & 7);
            if (wt == 0) ReadVarint(pay, ref p, end);
            else if (wt == 1) p += 8; else if (wt == 5) p += 4;
            else if (wt == 2) {
                int l = (int)ReadVarint(pay, ref p, end); if (p + l > end) break;
                if (fn == 2) {
                    int sp = p, send = p + l; ulong lo = 0, hi = 0;
                    while (sp < send) {
                        ulong st = ReadVarint(pay, ref sp, send); int sf = (int)(st >> 3), sw = (int)(st & 7);
                        if (sw == 1 && sp + 8 <= send) { ulong v = BitConverter.ToUInt64(pay, sp); sp += 8; if (sf == 1) lo = v; else if (sf == 2) hi = v; }
                        else break;
                    }
                    res.Add(new[] { lo, hi });
                }
                p += l;
            } else break;
        }
        return res;
    }

    static float[] ParseStdSensorFloats(byte[] pay, out int status) {
        status = 0; var flts = new List<float>(); int p = 0, end = pay.Length;
        while (p < end) {
            ulong tag = ReadVarint(pay, ref p, end); int fn = (int)(tag >> 3), wt = (int)(tag & 7);
            if (wt == 0) { ulong v = ReadVarint(pay, ref p, end); if (fn == 2) status = (int)v; }
            else if (wt == 5 && p + 4 <= end) { float f = BitConverter.ToSingle(pay, p); p += 4; if (fn == 1) flts.Add(f); }
            else if (wt == 2) {
                int l = (int)ReadVarint(pay, ref p, end); if (p + l > end) break;
                if (fn == 1) { for (int i = 0; i + 4 <= l; i += 4) flts.Add(BitConverter.ToSingle(pay, p + i)); }
                p += l;
            } else if (wt == 1) p += 8;
            else break;
        }
        return flts.ToArray();
    }

    static int ParseOrientState(byte[] pay) {
        int p = 0, end = pay.Length;
        while (p < end) {
            ulong tag = ReadVarint(pay, ref p, end); int fn = (int)(tag >> 3), wt = (int)(tag & 7);
            if (wt == 0) { ulong v = ReadVarint(pay, ref p, end); if (fn == 1) return (int)(long)v; }
            else if (wt == 1) p += 8; else if (wt == 5) p += 4;
            else if (wt == 2) { int l = (int)ReadVarint(pay, ref p, end); p += l; }
            else break;
        }
        return -1;
    }

    static ulong[] LookupSuid(SafeFileHandle h, uint dn, uint dp, ref ushort txn, string dt) {
        uint tmp; while (RecvQrtr(h, out tmp) != null) {}
        var inner = new List<byte>(); PutBytes(inner, 1, Encoding.ASCII.GetBytes(dt));
        SendQrtr(h, PORT_SUID, dn, dp, WrapQmi(txn++, BuildClientReq(0xababababababababUL, 0xababababababababUL, 512, inner.ToArray())));
        int dl = Environment.TickCount + 500;
        while (Environment.TickCount < dl) {
            var q = RecvQrtr(h, out tmp); if (q == null) { Thread.Sleep(15); continue; }
            var pr = ExtractIndProto(q); if (pr == null) continue;
            foreach (var ev in ParseEvents(pr)) {
                if (ev.Item1 == 768) {
                    var list = ParseSuids(ev.Item2);
                    return list.Count > 0 ? list[0] : null;
                }
            }
        }
        return null;
    }

    static int GetBrightness() {
        try {
            using (var s = new ManagementObjectSearcher("root\\wmi", "SELECT CurrentBrightness FROM WmiMonitorBrightness"))
            foreach (ManagementObject o in s.Get()) return Convert.ToInt32(o["CurrentBrightness"]);
        } catch {}
        return -1;
    }

    static void SetBrightness(int pct) {
        if (pct < 0) pct = 0; if (pct > 100) pct = 100;
        try {
            using (var s = new ManagementObjectSearcher("root\\wmi", "SELECT * FROM WmiMonitorBrightnessMethods"))
            foreach (ManagementObject o in s.Get()) {
                o.InvokeMethod("WmiSetBrightness", new object[] { (uint)0, (byte)pct });
                return;
            }
        } catch {}
    }

    static int LuxToPct(double lux) {
        if (lux < 0) lux = 0;
        int p = (int)Math.Round(5.0 + 28.0 * Math.Log10(1.0 + lux * 1.2));
        return p < 5 ? 5 : (p > 100 ? 100 : p);
    }

    [STAThread]
    static int Main(string[] args) {
        for (int i = 0; i < args.Length; i++) {
            string a = args[i];
            if (a == "log" || a == "-v") gLog = true;
            else if (a == "toggle-bright") {
                bool on = !GetSetting(VAL_BRIGHT, true);
                SetSetting(VAL_BRIGHT, on);
                ShowToast(on ? "Auto-brightness: ON" : "Auto-brightness: OFF");
                return 0;
            } else if (a == "toggle-rotate") {
                bool on = !GetSetting(VAL_ROTATE, true);
                SetSetting(VAL_ROTATE, on);
                ShowToast(on ? "Auto-rotate: ON" : "Auto-rotate: OFF");
                return 0;
            } else if (a == "rotate" && i + 1 < args.Length) {
                int deg = int.Parse(args[i + 1]);
                int dmdo = deg == 90 ? 1 : (deg == 180 ? 2 : (deg == 270 ? 3 : 0));
                int rc = SetOrientation(dmdo);
                Log("rotate {0} -> rc={1}", deg, rc);
                return rc;
            }
        }

        SafeFileHandle h = null;
        uint dn = 0, dp = 0;
        ulong[] alsId = null, accelId = null;
        ushort txn = 1;

        for (int tries = 0; tries < 90; tries++) {
            if (h == null || h.IsInvalid) {
                h = CreateFile(@"\\.\SpesAudio", 0xC0000000u, 3, IntPtr.Zero, 3, 0, IntPtr.Zero);
                if (h.IsInvalid) { Thread.Sleep(1000); continue; }
            }
            if (dp == 0) {
                var lb = new byte[4 + 64 * 16]; int ret;
                if (DeviceIoControl(h, IOCTL_QRTR_LIST, null, 0, lb, lb.Length, out ret, IntPtr.Zero)) {
                    uint cnt = BitConverter.ToUInt32(lb, 0);
                    for (int i = 0; i < cnt; i++) {
                        int o = 4 + i * 16;
                        if (BitConverter.ToUInt32(lb, o) == 0x190) {
                            dn = BitConverter.ToUInt32(lb, o + 8); dp = BitConverter.ToUInt32(lb, o + 12);
                            Log("Found svc 0x190 @ {0}:{1:x}", dn, dp);
                        }
                    }
                }
                if (dp == 0) { Thread.Sleep(1000); continue; }
            }
            if (alsId == null) alsId = LookupSuid(h, dn, dp, ref txn, "ambient_light");
            if (accelId == null) accelId = LookupSuid(h, dn, dp, ref txn, "accel");
            if (alsId != null && accelId != null) break;
            Thread.Sleep(1000);
        }

        if (alsId == null && accelId == null) { Log("No sensors found; exiting."); return 1; }
        if (alsId != null) {
            Log("Subscribing ambient_light {0:x16}:{1:x16}", alsId[0], alsId[1]);
            SendQrtr(h, PORT_ALS, dn, dp, WrapQmi(txn++, BuildClientReq(alsId[0], alsId[1], 514, null)));
        }
        bool accelActive = false;
        if (accelId != null && GetSetting(VAL_ROTATE, true)) {
            Log("Subscribing accel 5 Hz {0:x16}:{1:x16}", accelId[0], accelId[1]);
            var cfg = new List<byte>(); PutTag(cfg, 1, 5); cfg.AddRange(BitConverter.GetBytes(5.0f));
            SendQrtr(h, PORT_ACCEL, dn, dp, WrapQmi(txn++, BuildClientReq(accelId[0], accelId[1], 513, cfg.ToArray())));
            accelActive = true;
        }

        double emaLux = -1;
        int curPct = GetBrightness(); if (curPct < 0) curPct = 50;
        int lastSet = curPct, userBias = 0, targetPct = curPct;
        int lastStepTick = Environment.TickCount;
        int candDmdo = -1, candTicks = 0, lastDmdo = -1;
        int lastFlagCheck = Environment.TickCount;

        while (true) {
            uint dst;
            var q = RecvQrtr(h, out dst);
            if (q != null) {
                var pr = ExtractIndProto(q);
                if (pr != null) {
                    foreach (var ev in ParseEvents(pr)) {
                        if (dst == PORT_ALS && ev.Item1 == 1025) {
                            int st; var f = ParseStdSensorFloats(ev.Item2, out st);
                            if (f.Length >= 1 && st >= 1) {
                                double lux = Math.Max(0, f[0]);
                                if (emaLux < 0) emaLux = lux;
                                else {
                                    double alpha = (lux > emaLux) ? 0.35 : 0.20;
                                    emaLux = emaLux * (1.0 - alpha) + lux * alpha;
                                }
                                if (GetSetting(VAL_BRIGHT, true)) {
                                    int actual = GetBrightness();
                                    if (actual >= 0 && Math.Abs(actual - lastSet) >= 3) {
                                        userBias = Math.Max(-40, Math.Min(40, actual - LuxToPct(emaLux)));
                                        curPct = actual; lastSet = actual;
                                        Log("Manual brightness override: actual={0}% bias={1}", actual, userBias);
                                    }
                                    int want = Math.Max(5, Math.Min(100, LuxToPct(emaLux) + userBias));
                                    if (Math.Abs(want - targetPct) >= 4) {
                                        targetPct = want;
                                        Log("lux={0:F1} ema={1:F1} -> target={2}%", lux, emaLux, targetPct);
                                    }
                                }
                            }
                        } else if (dst == PORT_ACCEL && ev.Item1 == 1025) {
                            int st; var f = ParseStdSensorFloats(ev.Item2, out st);
                            if (f.Length >= 3 && st >= 1 && GetSetting(VAL_ROTATE, true)) {
                                float ax = f[0], ay = f[1], az = f[2];
                                // Ignore when phone is nearly flat on a desk (|az| > 7.5 m/s^2)
                                if (Math.Abs(az) < 7.5f) {
                                    int want = -1;
                                    if (ay > 6.5f && Math.Abs(ax) < 4.5f) want = 0;        // upright portrait
                                    else if (ax > 6.5f && Math.Abs(ay) < 4.5f) want = 3;   // CCW 90 (camera left -> DMDO_270)
                                    else if (ax < -6.5f && Math.Abs(ay) < 4.5f) want = 1;  // CW 90 (camera right -> DMDO_90)
                                    else if (ay < -6.5f && Math.Abs(ax) < 4.5f) want = 2;  // upside-down 180
                                    if (want >= 0) {
                                        if (want == candDmdo) {
                                            if (candTicks < 100) candTicks++;
                                            if (candTicks == 10 && want != lastDmdo) {
                                                // Note: accel native min ODR is 25 Hz -> 10 samples = ~400 ms debounce
                                                if (SetOrientation(want) == 0) lastDmdo = want;
                                            }
                                        } else {
                                            candDmdo = want; candTicks = 1;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }

            int now = Environment.TickCount;
            // Enable/disable accel stream cleanly when user toggles Auto Rotate
            if (accelId != null && (now - lastFlagCheck) >= 500) {
                lastFlagCheck = now;
                bool wantAccel = GetSetting(VAL_ROTATE, true);
                if (wantAccel != accelActive) {
                    if (wantAccel) {
                        var cfg = new List<byte>(); PutTag(cfg, 1, 5); cfg.AddRange(BitConverter.GetBytes(5.0f));
                        SendQrtr(h, PORT_ACCEL, dn, dp, WrapQmi(txn++, BuildClientReq(accelId[0], accelId[1], 513, cfg.ToArray())));
                        candDmdo = -1; candTicks = 0; lastDmdo = -1;
                    } else {
                        SendQrtr(h, PORT_ACCEL, dn, dp, WrapQmi(txn++, BuildClientReq(accelId[0], accelId[1], 10, null)));
                    }
                    accelActive = wantAccel;
                    Log("accel stream -> {0}", accelActive ? "ON" : "OFF");
                }
            }
            if (GetSetting(VAL_BRIGHT, true) && curPct != targetPct && (now - lastStepTick) >= 50) {
                int diff = targetPct - curPct;
                int step = Math.Abs(diff) > 10 ? 3 : (Math.Abs(diff) > 3 ? 2 : 1);
                curPct += (diff > 0) ? step : -step;
                SetBrightness(curPct);
                lastSet = curPct;
                lastStepTick = now;
            }
            if (q == null) Thread.Sleep(30);
        }
    }
}
