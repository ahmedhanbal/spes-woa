// SpesControl: one window for restarts, brightness, rotation and the GPU switches of the Redmi Note 11 (spes) under Windows.
// It only drives what is already there:
//   restart into Android/OrangeFox  spesboot.exe (asks, checks the slot, needs administrator rights itself)
//   brightness                      WMI WmiMonitorBrightness, the same path as the Windows slider
//   auto brightness, auto rotate    HKCU\Software\Spes, read twice a second by spessensors.exe
//   rotate                          spessensors.exe rotate <0|90|180|270>
//   SIM card, APN                   SimSlot and Apn in the parameters of the SpesWifi service (the modem driver), read at the start
//   GPU switches                    HKLM\SOFTWARE\Spes\Gpu, and GpuMhz in the parameters of the SpesGpuW service
// Runs without administrator rights. Saving GPU switches starts "SpesControl.exe set <name>=<value>..." elevated, which accepts
// only the names and values in GpuSetting.All, and an APN name.
// Build: csc /codepage:65001 /target:winexe /win32manifest:app.manifest /r:System.Management.dll SpesControl.cs
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.Drawing;
using System.Drawing.Drawing2D;
using System.IO;
using System.Management;
using System.Runtime.InteropServices;
using System.Threading;
using System.Windows.Forms;
using Microsoft.Win32;

static class Native {
  [StructLayout(LayoutKind.Sequential)] public struct GESTURECONFIG { public uint Id, Want, Block; }
  [DllImport("user32.dll")] public static extern bool SetGestureConfig(IntPtr h, uint r, uint n, ref GESTURECONFIG c, uint size);
  [DllImport("user32.dll")] public static extern bool LockWorkStation();
  [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int cmd);
  [DllImport("dwmapi.dll")] public static extern int DwmSetWindowAttribute(IntPtr h, int attr, ref int v, int size);
}

// ---------------------------------------------------------------- GPU settings

class GpuSetting {
  const string Gpu = @"SOFTWARE\Spes\Gpu", Driver = @"SYSTEM\CurrentControlSet\Services\SpesGpuW\Parameters",
               Modem = @"SYSTEM\CurrentControlSet\Services\SpesWifi\Parameters";
  public string Key, Name; public int Default; public int[] Allowed;
  public static readonly GpuSetting D3D   = new GpuSetting { Key = Gpu, Name = "UmdEnable", Default = 1, Allowed = new[] { 0, 1 } };
  public static readonly GpuSetting D3D11 = new GpuSetting { Key = Gpu, Name = "D3D11Ddi",  Default = 0, Allowed = new[] { 0, 1, 2 } };
  public static readonly GpuSetting GL    = new GpuSetting { Key = Gpu, Name = "WglEnable", Default = 1, Allowed = new[] { 0, 1 } };
  public static readonly GpuSetting VK    = new GpuSetting { Key = Gpu, Name = "VkEnable",  Default = 1, Allowed = new[] { 0, 1 } };
  // 0 = 300 MHz. Only the clocks already used on the phone; the stock kernel has more (up to 1260), untried here.
  public static readonly GpuSetting Clock = new GpuSetting { Key = Driver, Name = "GpuMhz", Default = 1025, Allowed = new[] { 0, 600, 785, 1025 } };
  // 0 = the first card found (the modem prefers slot 1)
  public static readonly GpuSetting Sim = new GpuSetting { Key = Modem, Name = "SimSlot", Default = 0, Allowed = new[] { 0, 1, 2 } };
  public static readonly GpuSetting[] All = { D3D, D3D11, GL, VK, Clock, Sim };

  // the APN: letters, digits, dot, dash, underscore; empty = from the driver's list for the network of the SIM
  public static bool ApnOk(string a) { return a.Length <= 63 && Array.TrueForAll(a.ToCharArray(), c => c < 128 && (char.IsLetterOrDigit(c) || c == '.' || c == '-' || c == '_')); }
  public static string ReadApn() {
    try { using (var root = Root()) using (var k = root.OpenSubKey(Modem)) return (k == null ? null : k.GetValue("Apn") as string) ?? ""; }
    catch (Exception) { return ""; }
  }
  static void WriteApn(string a) {
    using (var root = Root()) using (var k = root.CreateSubKey(Modem)) { if (a.Length == 0) k.DeleteValue("Apn", false); else k.SetValue("Apn", a, RegistryValueKind.String); }
  }

  static RegistryKey Root() { return RegistryKey.OpenBaseKey(RegistryHive.LocalMachine, RegistryView.Registry64); }
  public int Read() {
    try {
      using (var root = Root()) using (var k = root.OpenSubKey(Key)) {
        object v = k == null ? null : k.GetValue(Name);
        return v is int ? (int)v : Default;
      }
    } catch (Exception) { return Default; }
  }
  public void Write(int value) {
    using (var root = Root()) using (var k = root.CreateSubKey(Key)) k.SetValue(Name, value, RegistryValueKind.DWord);
  }

  // the elevated side: check everything first, then write
  public static int Set(string[] args, int first) {
    var todo = new List<KeyValuePair<GpuSetting, int>>(); string apn = null;
    for (int i = first; i < args.Length; i++) {
      var p = args[i].Split('='); int value;
      if (p.Length == 2 && p[0] == "Apn" && ApnOk(p[1])) { apn = p[1]; continue; }
      GpuSetting s = p.Length == 2 ? Array.Find(All, x => x.Name == p[0]) : null;
      if (s == null || !int.TryParse(p[1], out value) || Array.IndexOf(s.Allowed, value) < 0) return 2;
      todo.Add(new KeyValuePair<GpuSetting, int>(s, value));
    }
    if (todo.Count == 0 && apn == null) return 2;
    try { foreach (var t in todo) t.Key.Write(t.Value); if (apn != null) WriteApn(apn); return 0; } catch (Exception) { return 1; }
  }
}

// ---------------------------------------------------------------- brightness (WMI is slow, so it has its own thread)

class Brightness {
  readonly AutoResetEvent wake = new AutoResetEvent(false);
  readonly object gate = new object();
  int wanted = -1;
  public event Action<int> Changed;                          // on the worker thread; -1 = no panel with a brightness control

  public void Start() { new Thread(Loop) { IsBackground = true }.Start(); }
  public void Set(int pct) { lock (gate) wanted = pct; wake.Set(); }

  void Loop() {
    while (true) {
      int w; lock (gate) { w = wanted; wanted = -1; }
      if (w >= 0) Write(w);
      else { int now = Read(); var c = Changed; if (c != null) c(now); }
      wake.WaitOne(1500);
    }
  }
  static int Read() {
    try {
      using (var s = new ManagementObjectSearcher(@"root\wmi", "SELECT CurrentBrightness FROM WmiMonitorBrightness"))
      foreach (ManagementObject o in s.Get()) return Convert.ToInt32(o["CurrentBrightness"]);
    } catch (Exception) { }
    return -1;
  }
  static void Write(int pct) {
    try {
      using (var s = new ManagementObjectSearcher(@"root\wmi", "SELECT * FROM WmiMonitorBrightnessMethods"))
      foreach (ManagementObject o in s.Get()) { o.InvokeMethod("WmiSetBrightness", new object[] { 0u, (byte)pct }); return; }
    } catch (Exception) { }
  }
}

// ---------------------------------------------------------------- controls big enough for a finger

static class Look {
  public static readonly Color Back = Color.FromArgb(24, 24, 27), Card = Color.FromArgb(39, 39, 43), Button = Color.FromArgb(58, 58, 64),
                               Press = Color.FromArgb(82, 82, 90), Accent = Color.FromArgb(76, 160, 255), Text = Color.FromArgb(242, 242, 245),
                               Dim = Color.FromArgb(170, 170, 178), Off = Color.FromArgb(105, 105, 112);
  public static float Scale = 1;
  public static int S(int px) { return (int)Math.Round(px * Scale); }
  public static Font Font(float px, FontStyle style = FontStyle.Regular) { return new Font("Segoe UI", px * Scale, style, GraphicsUnit.Pixel); }
  public static GraphicsPath Round(RectangleF r, float radius) {
    float d = Math.Min(radius * 2, Math.Min(r.Width, r.Height)); var p = new GraphicsPath();
    p.AddArc(r.X, r.Y, d, d, 180, 90); p.AddArc(r.Right - d, r.Y, d, d, 270, 90);
    p.AddArc(r.Right - d, r.Bottom - d, d, d, 0, 90); p.AddArc(r.X, r.Bottom - d, d, d, 90, 90);
    p.CloseFigure(); return p;
  }
  public static void Fill(Graphics g, RectangleF r, float radius, Color c) { using (var p = Round(r, radius)) using (var b = new SolidBrush(c)) g.FillPath(b, p); }
}

abstract class Touch : Control {
  protected bool Down;
  protected Touch() {
    SetStyle(ControlStyles.AllPaintingInWmPaint | ControlStyles.OptimizedDoubleBuffer | ControlStyles.UserPaint | ControlStyles.ResizeRedraw, true);
    SetStyle(ControlStyles.StandardDoubleClick, false);     // two quick taps are two clicks
    BackColor = Look.Card; ForeColor = Look.Text; TabStop = true;
  }
  protected override void OnMouseDown(MouseEventArgs e) { Down = true; Focus(); Invalidate(); base.OnMouseDown(e); }
  protected override void OnMouseUp(MouseEventArgs e) { Down = false; Invalidate(); base.OnMouseUp(e); }
  protected override void OnMouseCaptureChanged(EventArgs e) { if (!Capture && Down) { Down = false; Invalidate(); } base.OnMouseCaptureChanged(e); }
  protected override void OnEnabledChanged(EventArgs e) { Invalidate(); base.OnEnabledChanged(e); }
  protected override void OnGotFocus(EventArgs e) { Invalidate(); base.OnGotFocus(e); }
  protected override void OnLostFocus(EventArgs e) { Invalidate(); base.OnLostFocus(e); }
  protected override void OnKeyDown(KeyEventArgs e) { if (e.KeyCode == Keys.Space || e.KeyCode == Keys.Enter) OnClick(EventArgs.Empty); base.OnKeyDown(e); }
  protected void FocusRing(Graphics g) {
    if (Focused && ShowFocusCues) using (var p = Look.Round(new RectangleF(1, 1, Width - 3, Height - 3), Look.S(8))) using (var pen = new Pen(Look.Accent, 2)) g.DrawPath(pen, p);
  }
}

class Tile : Touch {
  bool selected;
  public bool Selected { get { return selected; } set { if (selected != value) { selected = value; Invalidate(); } } }
  public Tile(string text, Action click) { Text = text; AccessibleRole = AccessibleRole.PushButton; Click += (s, e) => click(); }
  protected override void OnTextChanged(EventArgs e) { Invalidate(); base.OnTextChanged(e); }
  protected override void OnPaint(PaintEventArgs e) {
    var g = e.Graphics; g.SmoothingMode = SmoothingMode.AntiAlias;
    Look.Fill(g, new RectangleF(0, 0, Width - 1, Height - 1), Look.S(8), Down ? Look.Press : selected ? Look.Accent : Look.Button);
    TextRenderer.DrawText(g, Text, Font, ClientRectangle, !Enabled ? Look.Off : selected && !Down ? Color.Black : Look.Text,
                          TextFormatFlags.HorizontalCenter | TextFormatFlags.VerticalCenter | TextFormatFlags.WordBreak);
    FocusRing(g);
  }
}

class Switch : Touch {
  readonly string note; bool on;
  public event Action<bool> Flipped;                         // by the user only
  public bool On { get { return on; } set { if (on != value) { on = value; Invalidate(); } } }
  public Switch(string text, string note) { Text = text; this.note = note; AccessibleRole = AccessibleRole.CheckButton; }
  protected override void OnClick(EventArgs e) { On = !on; if (Flipped != null) Flipped(on); base.OnClick(e); }
  protected override void OnPaint(PaintEventArgs e) {
    var g = e.Graphics; g.SmoothingMode = SmoothingMode.AntiAlias;
    int w = Look.S(46), h = Look.S(26), x = Width - w - Look.S(4), y = (Height - h) / 2, k = h - Look.S(8);
    Look.Fill(g, new RectangleF(x, y, w, h), h / 2f, !Enabled ? Look.Button : on ? Look.Accent : Look.Off);
    using (var b = new SolidBrush(on && Enabled ? Color.White : Look.Dim)) g.FillEllipse(b, on ? x + w - k - Look.S(4) : x + Look.S(4), y + Look.S(4), k, k);
    int half = note == null ? Height : Height / 2;
    var f = TextFormatFlags.Left | TextFormatFlags.EndEllipsis | TextFormatFlags.NoPadding;
    TextRenderer.DrawText(g, Text, Font, new Rectangle(0, 0, x - Look.S(8), half), Enabled ? Look.Text : Look.Off, f | (note == null ? TextFormatFlags.VerticalCenter : TextFormatFlags.Bottom));
    if (note != null) using (var small = Look.Font(12)) TextRenderer.DrawText(g, note, small, new Rectangle(0, half, x - Look.S(8), half), Look.Dim, f | TextFormatFlags.Top);
    FocusRing(g);
  }
}

class Slider : Touch {
  int value = 50;
  public event Action<int> Moved;                            // by the user only
  public bool Dragging { get { return Down; } }
  public int Value { get { return value; } set { value = Math.Max(0, Math.Min(100, value)); if (this.value != value) { this.value = value; Invalidate(); } } }
  public Slider() { AccessibleRole = AccessibleRole.Slider; AccessibleName = "Brightness"; }
  void Drag(int v) { Value = v; if (Moved != null) Moved(value); }
  void Follow(int x) { int r = Look.S(14); Drag((int)Math.Round((x - r) * 100.0 / Math.Max(1, Width - 2 * r))); }
  protected override void OnMouseDown(MouseEventArgs e) { base.OnMouseDown(e); Follow(e.X); }
  protected override void OnMouseMove(MouseEventArgs e) { if (Down) Follow(e.X); base.OnMouseMove(e); }
  protected override bool IsInputKey(Keys k) { return k == Keys.Left || k == Keys.Right || base.IsInputKey(k); }
  protected override void OnKeyDown(KeyEventArgs e) { if (e.KeyCode == Keys.Left) Drag(value - 5); else if (e.KeyCode == Keys.Right) Drag(value + 5); }
  protected override void WndProc(ref Message m) {
    if (m.Msg == 0x011A) {                                   // WM_GESTURENOTIFY: a finger here drags, it does not scroll the window
      var c = new Native.GESTURECONFIG { Id = 0, Want = 0, Block = 1 };
      Native.SetGestureConfig(Handle, 0, 1, ref c, (uint)Marshal.SizeOf(c));
    }
    base.WndProc(ref m);
  }
  protected override void OnPaint(PaintEventArgs e) {
    var g = e.Graphics; g.SmoothingMode = SmoothingMode.AntiAlias;
    int r = Look.S(14), h = Look.S(8), y = Height / 2; float x = r + (Width - 2 * r) * value / 100f;
    Look.Fill(g, new RectangleF(r, y - h / 2, Width - 2 * r, h), h / 2f, Look.Button);
    if (!Enabled) return;
    if (x > r + 1) Look.Fill(g, new RectangleF(r, y - h / 2, x - r, h), h / 2f, Look.Accent);
    using (var b = new SolidBrush(Down ? Look.Accent : Color.White)) g.FillEllipse(b, x - r + 2, y - r + 2, 2 * r - 4, 2 * r - 4);
    FocusRing(g);
  }
}

// a titled box that puts rows of equally wide controls under each other
class Card : Panel {
  readonly List<Control[]> rows = new List<Control[]>(); readonly List<int> heights = new List<int>();
  readonly string title;
  public Card(string title) { this.title = title; BackColor = Look.Card; DoubleBuffered = true; }
  public void Row(int height, params Control[] c) { rows.Add(c); heights.Add(height); Controls.AddRange(c); }
  public int Arrange(int width) {
    int pad = Look.S(14), gap = Look.S(8), y = Look.S(42); Width = width;
    for (int i = 0; i < rows.Count; i++) {
      int n = rows[i].Length, w = (width - 2 * pad - gap * (n - 1)) / n, h = Look.S(heights[i]);
      for (int j = 0; j < n; j++) rows[i][j].SetBounds(pad + j * (w + gap), y, w, h);
      y += h + gap;
    }
    return Height = y + pad - gap;
  }
  protected override void OnPaint(PaintEventArgs e) {
    using (var f = Look.Font(16, FontStyle.Bold)) TextRenderer.DrawText(e.Graphics, title, f, new Point(Look.S(12), Look.S(12)), Look.Text);
  }
}

// ---------------------------------------------------------------- the window

class MainForm : Form {
  const string Sensors = "spessensors.exe", Boot = "spesboot.exe", UserKey = @"Software\Spes";
  readonly Panel scroll = new Panel { Dock = DockStyle.Fill, AutoScroll = true, BackColor = Look.Back };
  readonly Card[] cards; readonly Tile[] tabs; readonly Panel bar = new Panel { Dock = DockStyle.Top, BackColor = Look.Back }; int tab;
  readonly Slider slider = new Slider();
  readonly Label percent = new Label { TextAlign = ContentAlignment.MiddleLeft, ForeColor = Look.Text }, status = new Label { ForeColor = Look.Dim, TextAlign = ContentAlignment.MiddleLeft };
  readonly Switch autoBright = new Switch("Auto brightness", null), autoRotate = new Switch("Auto rotate", null);
  readonly Switch d3d = new Switch("Direct3D", "Apps, browsers and the desktop"), d3d11 = new Switch("Direct3D 11.1 and video", "Hardware video decoding in apps"),
                  gl = new Switch("OpenGL", null), vk = new Switch("Vulkan", null);
  readonly Tile saveSim; readonly List<Tile> sims = new List<Tile>(); int sim;
  readonly TextBox apn = new TextBox { MaxLength = 63, BackColor = Look.Button, ForeColor = Look.Text, BorderStyle = BorderStyle.FixedSingle };
  readonly Label simStatus = new Label { ForeColor = Look.Dim, TextAlign = ContentAlignment.MiddleLeft };
  readonly Tile save; readonly List<Tile> clocks = new List<Tile>(), turns = new List<Tile>();
  readonly Brightness bright = new Brightness();
  readonly System.Windows.Forms.Timer poll = new System.Windows.Forms.Timer { Interval = 1000 };
  int clock;

  public MainForm() {
    Text = "Spes Control"; BackColor = Look.Back; Font = Look.Font(15); AutoScaleMode = AutoScaleMode.None; KeyPreview = true;
    Icon = MakeIcon();
    var area = Screen.PrimaryScreen.WorkingArea;
    ClientSize = new Size(Math.Min(Look.S(460), area.Width), Math.Min(Look.S(800), area.Height - Look.S(40)));
    StartPosition = FormStartPosition.CenterScreen; MinimumSize = new Size(Look.S(300), Look.S(300));

    var restart = new Card("Restart and shut down");
    var android = new Tile("Android", () => Launch(Boot, "android")); var fox = new Tile("OrangeFox", () => Launch(Boot, "recovery"));
    android.Enabled = fox.Enabled = Find(Boot) != null;
    restart.Row(52, new Tile("Windows", () => Shutdown("/r", "Restart Windows")), android, fox);
    restart.Row(52, new Tile("Shut down", () => Shutdown("/s", "Shut the phone down")), new Tile("Lock, screen off", LockAndScreenOff));

    var display = new Card("Display");
    display.Row(24, percent); display.Row(44, slider); display.Row(40, autoBright); display.Row(40, autoRotate);
    var names = new[] { "Upright", "90°", "180°", "270°" }; var degrees = new[] { 0, 90, 180, 270 };
    for (int i = 0; i < 4; i++) { int d = degrees[i]; turns.Add(new Tile(names[i], () => Rotate(d)) { Enabled = Find(Sensors) != null }); }
    display.Row(48, turns.ToArray());

    var phone = new Card("Mobile data");
    foreach (int n in GpuSetting.Sim.Allowed) { int slot = n; sims.Add(new Tile(n == 0 ? "Automatic" : "SIM " + n, () => { sim = slot; ShowSim(); }) { Tag = n }); }
    phone.Row(48, sims.ToArray());
    phone.Row(20, new Label { Text = "APN (empty = automatic)", ForeColor = Look.Dim, TextAlign = ContentAlignment.MiddleLeft });
    apn.Font = Look.Font(17); phone.Row(34, apn);
    saveSim = new Tile("Save", () => SaveSim());
    phone.Row(48, saveSim); phone.Row(36, simStatus);
    apn.TextChanged += (s, e) => ShowSim();

    var gpu = new Card("Graphics");
    gpu.Row(48, d3d); gpu.Row(48, d3d11); gpu.Row(40, gl); gpu.Row(40, vk);
    gpu.Row(20, new Label { Text = "GPU clock (MHz)", ForeColor = Look.Dim, TextAlign = ContentAlignment.MiddleLeft });
    foreach (int m in GpuSetting.Clock.Allowed) { int mhz = m; clocks.Add(new Tile(m == 0 ? "300" : m.ToString(), () => { clock = mhz; ShowGpu(); }) { Tag = m }); }
    gpu.Row(44, clocks.ToArray());
    save = new Tile("Save", Save);
    gpu.Row(48, new Tile("All on", () => AllGpu(true)), new Tile("All off", () => AllGpu(false)), save);
    gpu.Row(36, status);

    // one section at a time; restarts last and out of the way of the others
    cards = new[] { display, phone, gpu, restart };
    var titles = new[] { "Display", "Mobile", "Graphics", "Power" }; tabs = new Tile[cards.Length];
    for (int i = 0; i < tabs.Length; i++) { int n = i; tabs[i] = new Tile(titles[i], () => ShowTab(n)); }
    bar.Controls.AddRange(tabs); bar.Height = Look.S(64);
    scroll.Controls.AddRange(cards); Controls.Add(scroll); Controls.Add(bar);
    ShowTab(0);
    scroll.ClientSizeChanged += (s, e) => Arrange();

    slider.Enabled = false; percent.Text = "Brightness";
    slider.Moved += v => { percent.Text = "Brightness " + v + " %"; bright.Set(v); };
    bright.Changed += v => { try { BeginInvoke((Action)(() => ShowBrightness(v))); } catch (InvalidOperationException) { } };
    autoBright.Flipped += v => SetUser("AutoBrightness", v);
    autoRotate.Flipped += v => SetUser("AutoRotate", v);
    foreach (var s in new[] { d3d, d3d11, gl, vk }) s.Flipped += v => ShowGpu();
    d3d.Flipped += v => { if (!v) d3d11.On = false; ShowGpu(); };
    d3d11.Flipped += v => { if (v) d3d.On = true; ShowGpu(); };
    poll.Tick += (s, e) => ReadUser();
    LoadGpu(); LoadSim(); ReadUser(); Arrange();
  }

  protected override void OnHandleCreated(EventArgs e) {
    base.OnHandleCreated(e); int dark = 1; Native.DwmSetWindowAttribute(Handle, 20, ref dark, 4);
  }
  protected override void OnShown(EventArgs e) { base.OnShown(e); bright.Start(); poll.Start(); }

  protected override void WndProc(ref Message m) {
    base.WndProc(ref m);
    if (m.Msg == 0x007E && IsHandleCreated) BeginInvoke((Action)Fit);                               // WM_DISPLAYCHANGE: the phone was turned
  }
  void Fit() {
    if (WindowState != FormWindowState.Normal) return;
    var a = Screen.FromControl(this).WorkingArea; int w = Math.Min(Width, a.Width), h = Math.Min(Height, a.Height);
    SetBounds(Math.Max(a.X, Math.Min(Left, a.Right - w)), Math.Max(a.Y, Math.Min(Top, a.Bottom - h)), w, h);
  }

  void ShowTab(int n) {
    tab = n;
    for (int i = 0; i < cards.Length; i++) { cards[i].Visible = i == n; tabs[i].Selected = i == n; }
    scroll.AutoScrollPosition = Point.Empty; Arrange();
  }

  void Arrange() {
    if (cards == null || tabs == null) return;
    int gap = Look.S(10), full = scroll.ClientSize.Width, w = Math.Min(full - gap * 2, Look.S(700)), each = (ClientSize.Width - gap * (tabs.Length + 1)) / tabs.Length;
    if (w < 50 || each < 10) return;
    for (int i = 0; i < tabs.Length; i++) tabs[i].SetBounds(gap + i * (each + gap), gap, each, bar.Height - gap * 2);
    var at = scroll.AutoScrollPosition;
    scroll.SuspendLayout();
    int h = cards[tab].Arrange(w);
    cards[tab].Location = new Point((full - w) / 2 + at.X, at.Y);
    scroll.AutoScrollMinSize = new Size(0, h + gap);
    scroll.ResumeLayout();
  }

  static Icon MakeIcon() {
    using (var b = new Bitmap(32, 32)) {
      using (var g = Graphics.FromImage(b)) {
        g.SmoothingMode = SmoothingMode.AntiAlias; Look.Fill(g, new RectangleF(1, 1, 30, 30), 7, Look.Accent);
        using (var p = new Pen(Color.White, 3)) { g.DrawLine(p, 8, 11, 24, 11); g.DrawLine(p, 8, 21, 24, 21); }
        g.FillEllipse(Brushes.White, 15, 6, 10, 10); g.FillEllipse(Brushes.White, 7, 16, 10, 10);
      }
      return Icon.FromHandle(b.GetHicon());
    }
  }

  // ---- helpers around the other tools
  static string Find(string exe) {
    foreach (string dir in new[] { Application.StartupPath, Path.Combine(Environment.SystemDirectory, "spes"), @"C:\spes\bin" }) {
      string p = Path.Combine(dir, exe); if (File.Exists(p)) return p;
    }
    return null;
  }
  void Fail(string text) { MessageBox.Show(this, text, Text, MessageBoxButtons.OK, MessageBoxIcon.Warning); }
  void Launch(string exe, string args) {
    try { Process.Start(new ProcessStartInfo(Find(exe) ?? exe, args) { UseShellExecute = true }); }
    catch (Win32Exception e) { if (e.NativeErrorCode != 1223) Fail(exe + ": " + e.Message); }       // 1223: "No" to the administrator question
  }
  void Shutdown(string how, string question) {
    if (MessageBox.Show(this, question + " now?\n\nUnsaved work is lost.", Text, MessageBoxButtons.OKCancel) != DialogResult.OK) return;
    try { Process.Start(new ProcessStartInfo(Path.Combine(Environment.SystemDirectory, "shutdown.exe"), how + " /t 0") { UseShellExecute = false, CreateNoWindow = true }); }
    catch (Win32Exception e) { Fail(e.Message); }
  }
  void LockAndScreenOff() {
    if (!Native.LockWorkStation()) { Fail("Windows could not be locked."); return; }
    var t = new System.Windows.Forms.Timer { Interval = 700 };                                      // after the lock screen is up
    t.Tick += (s, e) => { t.Dispose(); Native.PostMessage((IntPtr)0xFFFF, 0x0112, (IntPtr)0xF170, (IntPtr)2); };
    t.Start();
  }

  // ---- display
  void ShowBrightness(int v) {
    slider.Enabled = v >= 0;
    if (v < 0) percent.Text = "Brightness: no control for this screen";
    else if (!slider.Dragging) { slider.Value = v; percent.Text = "Brightness " + v + " %"; }
  }
  static bool User(string name) {
    using (var k = Registry.CurrentUser.OpenSubKey(UserKey)) { object v = k == null ? null : k.GetValue(name); return !(v is int) || (int)v != 0; }
  }
  static void SetUser(string name, bool on) { using (var k = Registry.CurrentUser.CreateSubKey(UserKey)) k.SetValue(name, on ? 1 : 0, RegistryValueKind.DWord); }
  void ReadUser() { autoBright.On = User("AutoBrightness"); autoRotate.On = User("AutoRotate"); }
  void Rotate(int degrees) {
    if (autoRotate.On) { autoRotate.On = false; SetUser("AutoRotate", false); }                     // or the sensor turns it straight back
    try { Process.Start(new ProcessStartInfo(Find(Sensors), "rotate " + degrees) { UseShellExecute = false, CreateNoWindow = true }).Dispose(); }
    catch (Exception e) { Fail("Not rotated: " + e.Message); }
  }

  // ---- GPU
  void LoadGpu() {
    d3d.On = GpuSetting.D3D.Read() != 0; d3d11.On = GpuSetting.D3D11.Read() != 0; gl.On = GpuSetting.GL.Read() != 0; vk.On = GpuSetting.VK.Read() != 0;
    clock = GpuSetting.Clock.Read(); ShowGpu();
  }
  void AllGpu(bool on) { d3d.On = d3d11.On = gl.On = vk.On = on; ShowGpu(); }
  List<string> Changes() {
    var c = new List<string>(); int old = GpuSetting.D3D11.Read();
    Action<GpuSetting, int> add = (s, v) => { if (s.Read() != v) c.Add(s.Name + "=" + v); };
    add(GpuSetting.D3D, d3d.On ? 1 : 0); add(GpuSetting.D3D11, !d3d11.On ? 0 : old != 0 ? old : 1);  // keeps 2 (also dwm.exe) when it was set by hand
    add(GpuSetting.GL, gl.On ? 1 : 0); add(GpuSetting.VK, vk.On ? 1 : 0); add(GpuSetting.Clock, clock);
    return c;
  }
  void ShowGpu() {
    foreach (var t in clocks) t.Selected = (int)t.Tag == clock;
    int n = Changes().Count; save.Enabled = save.Selected = n > 0;
    status.Text = n > 0 ? "Not saved yet." : "Off means software rendering. Changes need a restart.";
  }
  void Save() {
    var c = Changes(); if (c.Count == 0 || !Apply(c)) return;
    LoadGpu(); status.Text = "Saved. Restart Windows to use the new settings.";
    Shutdown("/r", "Saved. Restart Windows");
  }
  bool Apply(List<string> c) {
    try {
      using (var p = Process.Start(new ProcessStartInfo(Application.ExecutablePath, "set " + string.Join(" ", c)) { UseShellExecute = true, Verb = "runas" })) {
        p.WaitForExit();
        if (p.ExitCode != 0) { Fail("The settings were not saved (code " + p.ExitCode + ")."); return false; }
      }
    } catch (Win32Exception e) { if (e.NativeErrorCode != 1223) Fail("Not saved: " + e.Message); return false; }
    return true;
  }

  // ---- SIM card and APN
  void LoadSim() { sim = GpuSetting.Sim.Read(); apn.Text = GpuSetting.ReadApn(); ShowSim(); }
  List<string> SimChanges() {
    var c = new List<string>(); string a = apn.Text.Trim();
    if (sim != GpuSetting.Sim.Read()) c.Add("SimSlot=" + sim);
    if (a != GpuSetting.ReadApn()) c.Add("Apn=" + a);
    return c;
  }
  void ShowSim() {
    foreach (var t in sims) t.Selected = (int)t.Tag == sim;
    bool ok = GpuSetting.ApnOk(apn.Text.Trim()), changed = SimChanges().Count > 0;
    saveSim.Enabled = saveSim.Selected = ok && changed;
    simStatus.Text = !ok ? "An APN has only letters, digits, dots and dashes." : changed ? "Not saved yet." : "Changes need a restart.";
  }
  void SaveSim() {
    var c = SimChanges(); if (c.Count == 0 || !Apply(c)) return;
    LoadSim(); simStatus.Text = "Saved. Restart Windows to use the new settings.";
    Shutdown("/r", "Saved. Restart Windows");
  }

  [STAThread]
  static int Main(string[] args) {
    if (args.Length > 0 && args[0] == "set") return GpuSetting.Set(args, 1);
    bool first;
    using (new Mutex(true, "SpesControl", out first)) {
      if (!first) {
        foreach (var p in Process.GetProcessesByName(Process.GetCurrentProcess().ProcessName))
          if (p.MainWindowHandle != IntPtr.Zero) { Native.ShowWindow(p.MainWindowHandle, 9); Native.SetForegroundWindow(p.MainWindowHandle); }
        return 0;
      }
      Application.EnableVisualStyles(); Application.SetCompatibleTextRenderingDefault(false);
      using (var g = Graphics.FromHwnd(IntPtr.Zero)) Look.Scale = g.DpiX / 96f;
      Application.Run(new MainForm());
    }
    return 0;
  }
}
