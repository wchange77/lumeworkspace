// 显示器拓扑：识别 / 规划布局 / 应用 / 备份与恢复。移植自测试版 display_topology.py（已实机验证的做法与踩坑都保留）。
//
// 目标布局：
//     (-1920,0) 左副屏(VDD)   (0,0) 主屏=电脑屏 1920×1080   (1920,0) 右副屏(VDD)     ← 键鼠活动区
//     (0,1080) 眼镜屏 / 其他屏                                                     ← 只做渲染输出，ClipCursor 挡住鼠标
// 所有改动都是标准显示设置（与"设置→屏幕"里手动改等价），不需要管理员权限。
using System.Runtime.InteropServices;
using System.Text.Json;
using static LumeSpatial.Core.Native;

namespace LumeSpatial.Core;

public enum DisplayRole { Main, Glasses, Vdd, Other }

public sealed record DisplayInfo(string Name, string HwId, DisplayRole Role, bool Primary, bool Attached,
                                 int X, int Y, int W, int H, int Hz, bool VddCloned = false)
{
    public int? Scale { get; init; }
    public Native.RECT Rect => new(X, Y, X + W, Y + H);
    public bool Contains(int x, int y) => Attached && x >= X && x < X + W && y >= Y && y < Y + H;
}

public sealed record Placement(int X, int Y, int W, int H, bool Detach = false);

public sealed class LayoutPlan
{
    public required Dictionary<string, Placement> Items { get; init; }
    public required Dictionary<int, string> ScreenByPos { get; init; }    // 位置 → 设备名（0 = 主屏）
    public required string Glasses { get; init; }
}

public static unsafe class DisplayTopology
{
    // 眼镜的 EDID 硬件 ID 由 GlassesProfile 外部配置提供（不写进开源代码）；VDD：MTT1337（VirtualDrivers "VDD by MTT"，公开驱动）
    static bool IsGlassesId(string hwid) => GlassesProfile.Current.IsGlassesId(hwid);
    public static readonly string[] VddIds = { "MTT1337" };
    // Windows 缩放档位（DPI 百分比），DisplayConfig 的"相对推荐值索引"基于此表
    public static readonly int[] DpiValues = { 100, 125, 150, 175, 200, 225, 250, 300, 350, 400, 450, 500 };

    /// <summary>所有显示操作都走这里。正式运行是真实 Windows；单元测试换成模拟电脑（v1.0.8）</summary>
    public static IDisplayBackend Backend { get; set; } = new Win32Backend();

    public static List<DisplayInfo> Enumerate() => Backend.Enumerate();
    public static HashSet<(int w, int h, int hz)> Modes(string name) => Backend.Modes(name);
    public static string? MonitorName(string adapter) => Backend.MonitorName(adapter);
    public static int? GetScale(string name) => Backend.GetScale(name);
    public static bool SetScale(string name, int percent) => Backend.SetScale(name, percent);
    static int Stage(string name, Placement p, int? hz) => Backend.Stage(name, p, hz);
    static int Commit() => Backend.Commit();
    static void DisplaySwitch(string mode) => Backend.DisplaySwitch(mode);

    sealed class Win32Backend : IDisplayBackend
    {
        public List<DisplayInfo> Enumerate() => Win32Enumerate();
        public HashSet<(int w, int h, int hz)> Modes(string name) => Win32Modes(name);
        public string? MonitorName(string name) => Win32MonitorName(name);
        public int? GetScale(string name) => Win32GetScale(name);
        public bool SetScale(string name, int percent) => Win32SetScale(name, percent);
        public int Stage(string name, Placement p, int? hz) => Win32Stage(name, p, hz);
        public int Commit() => Win32Commit();
        public void DisplaySwitch(string mode) => Win32DisplaySwitch(mode);
        public void Delay(int ms) => Thread.Sleep(ms);
    }

    // ---------------- 枚举 ----------------
    static List<(string hwid, bool active)> MonitorIds(string adapter)
    {
        var res = new List<(string, bool)>();
        for (int j = 0; ; j++)
        {
            var mon = new DISPLAY_DEVICEW { cb = Marshal.SizeOf<DISPLAY_DEVICEW>() };
            if (!EnumDisplayDevicesW(adapter, j, ref mon, EDD_GET_DEVICE_INTERFACE_NAME)) break;
            // DeviceID 形如 \\?\DISPLAY#MTT1337#1&33320f0&0&UID256#{...}
            var parts = (mon.DeviceID ?? "").Split('#');
            string hw = parts.Length > 2 ? parts[1].ToUpperInvariant() : "";
            if (hw != "") res.Add((hw, (mon.StateFlags & DISPLAY_DEVICE_ACTIVE) != 0));
        }
        return res;
    }

    /// <summary>所有显示输出（含未接入桌面的）</summary>
    static List<DisplayInfo> Win32Enumerate()
    {
        var res = new List<DisplayInfo>();
        for (int i = 0; ; i++)
        {
            var ad = new DISPLAY_DEVICEW { cb = Marshal.SizeOf<DISPLAY_DEVICEW>() };
            if (!EnumDisplayDevicesW(null, i, ref ad, 0)) break;
            var mons = MonitorIds(ad.DeviceName);
            if (mons.Count == 0) continue;          // 没有显示器挂着的空输出
            // 优先取"活动"的显示器；VDD 被 Windows 置为镜像模式时会作为额外显示器挂在笔记本输出下 → 角色按"非 VDD 优先"
            var ids = mons.Where(m => m.active).Select(m => m.hwid).ToList();
            if (ids.Count == 0) ids.Add(mons[0].hwid);
            var real = ids.Where(h => !VddIds.Contains(h)).ToList();
            string hwid = real.FirstOrDefault(IsGlassesId) ?? real.FirstOrDefault() ?? ids[0];
            bool attached = (ad.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0;
            bool primary = (ad.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) != 0;
            int x = 0, y = 0, w = 0, h = 0, hz = 0;
            if (attached)
            {
                var dm = DEVMODEW.Create();
                if (EnumDisplaySettingsW(ad.DeviceName, ENUM_CURRENT_SETTINGS, ref dm))
                    (x, y, w, h, hz) = (dm.dmPositionX, dm.dmPositionY, dm.dmPelsWidth, dm.dmPelsHeight, dm.dmDisplayFrequency);
            }
            var role = IsGlassesId(hwid) ? DisplayRole.Glasses
                     : VddIds.Contains(hwid) ? DisplayRole.Vdd
                     : primary ? DisplayRole.Main : DisplayRole.Other;
            res.Add(new DisplayInfo(ad.DeviceName, hwid, role, primary, attached, x, y, w, h, hz,
                                    real.Count > 0 && real.Count < ids.Count));
        }
        return res;
    }

    static HashSet<(int w, int h, int hz)> Win32Modes(string name)
    {
        var set = new HashSet<(int, int, int)>();
        var dm = DEVMODEW.Create();
        for (int i = 0; EnumDisplaySettingsW(name, i, ref dm); i++)
            set.Add((dm.dmPelsWidth, dm.dmPelsHeight, dm.dmDisplayFrequency));
        return set;
    }

    static int DisplayNumber(string name) => int.TryParse(new string(name.Where(char.IsDigit).ToArray()), out int n) ? n : 0;

    /// <summary>VDD 按设备编号排序（DISPLAY3 &lt; DISPLAY22）</summary>
    public static List<DisplayInfo> Vdds(IEnumerable<DisplayInfo> ds) =>
        ds.Where(d => d.Role == DisplayRole.Vdd).OrderBy(d => DisplayNumber(d.Name)).ToList();

    /// <summary>主屏 = 电脑自己的屏：Windows 主显示器；主显示器是眼镜/虚拟屏时（用户选了"仅第二屏幕"等）取另一块真实屏</summary>
    public static DisplayInfo? FindMain(IEnumerable<DisplayInfo> ds) =>
        ds.FirstOrDefault(d => d.Primary && d.Role is DisplayRole.Main or DisplayRole.Other)
        ?? ds.FirstOrDefault(d => d.Attached && d.Role is DisplayRole.Main or DisplayRole.Other);

    public static DisplayInfo? FindGlasses(IEnumerable<DisplayInfo> ds) =>
        ds.FirstOrDefault(d => d.Role == DisplayRole.Glasses && d.Attached) ?? ds.FirstOrDefault(d => d.Role == DisplayRole.Glasses);

    // ---------------- 不支持的眼镜（v1.0.6，KI-04） ----------------
    /// <summary>别家 AR 眼镜的显示器名称关键词（EDID 里的 Monitor Name，大写比较）。
    /// 注意：这张表是按各品牌产品名推测的，还没有用真机核对 EDID；拿到实物后用"导出日志"里的 system.txt 补充/修正</summary>
    public static readonly string[] OtherGlassesKeywords = { "GLASS", "XREAL", "NREAL", "ROKID", "VITURE", "RAYNEO", "INMO" };

    /// <summary>插着的显示器里有没有"别家的眼镜"：不是已配置的眼镜、不是虚拟屏、名称命中关键词。返回显示器名称（给用户看），没有返回 null</summary>
    public static string? FindUnsupportedGlasses(IEnumerable<DisplayInfo> ds)
    {
        foreach (var d in ds.Where(d => d.Role == DisplayRole.Other))
        {
            var name = MonitorName(d.Name);
            if (name != null && OtherGlassesKeywords.Any(k => name.ToUpperInvariant().Contains(k))) return name;
        }
        return null;
    }

    /// <summary>读显示器 EDID 里的名称（描述符 0xFC）。EDID 在 HKLM\SYSTEM\CurrentControlSet\Enum\DISPLAY\&lt;硬件ID&gt;\&lt;实例&gt;\Device Parameters，普通用户可读</summary>
    static string? Win32MonitorName(string adapter)
    {
        try
        {
            for (int j = 0; ; j++)
            {
                var mon = new DISPLAY_DEVICEW { cb = Marshal.SizeOf<DISPLAY_DEVICEW>() };
                if (!EnumDisplayDevicesW(adapter, j, ref mon, EDD_GET_DEVICE_INTERFACE_NAME)) return null;
                var parts = (mon.DeviceID ?? "").Split('#');                 // \\?\DISPLAY#硬件ID#实例#{guid}
                if (parts.Length < 3) continue;
                using var k = Microsoft.Win32.Registry.LocalMachine.OpenSubKey($@"SYSTEM\CurrentControlSet\Enum\DISPLAY\{parts[1]}\{parts[2]}\Device Parameters");
                if (k?.GetValue("EDID") is not byte[] edid || edid.Length < 128) continue;
                for (int o = 54; o <= 108; o += 18)
                    if (edid[o] == 0 && edid[o + 1] == 0 && edid[o + 3] == 0xFC)
                        return System.Text.Encoding.ASCII.GetString(edid, o + 5, 13).Split('\n')[0].Trim();
                return parts[1];                                              // 没有名称描述符：用硬件 ID 代替
            }
        }
        catch { return null; }
    }

    /// <summary>纯函数：根据显示器列表与屏位置算出目标布局。失败返回 null 并给出用户能看懂的原因。
    /// positions ⊂ {-1,0,1}；VDD 第 1 块 → 右（1），第 2 块 → 左（-1）；只用 1 块且在左边时用第 1 块。用不上的 VDD 从桌面断开。</summary>
    public static LayoutPlan? Plan(IReadOnlyList<DisplayInfo> ds, int[] positions, out List<string> problems,
                                   (int w, int h)? mainMode = null)
    {
        problems = new();
        var main = FindMain(ds);
        var glasses = FindGlasses(ds);
        var vdds = Vdds(ds);
        int need = positions.Count(p => p != 0);
        if (main is null) problems.Add("找不到电脑屏幕");
        if (glasses is null) problems.Add("找不到眼镜屏（确认眼镜已插好、眼镜已亮屏）");
        if (vdds.Count < need) problems.Add(vdds.Count == 0 ? "找不到虚拟屏（显示驱动未安装或被禁用）" : $"虚拟屏不够（需要 {need} 块，现在 {vdds.Count} 块）");
        if (problems.Count > 0) return null;

        var (mw, mh) = mainMode ?? (ScreenModel.ScreenW, ScreenModel.ScreenH);
        var items = new Dictionary<string, Placement> { [main!.Name] = new(0, 0, mw, mh) };
        var byPos = new Dictionary<int, string> { [0] = main.Name };
        var free = new List<DisplayInfo>(vdds);
        foreach (int p in positions.Where(p => p != 0).OrderByDescending(p => p))   // 先右后左：右边优先拿第 1 块
        {
            var v = free[0];
            free.RemoveAt(0);
            items[v.Name] = new(p > 0 ? mw : -ScreenModel.ScreenW, 0, ScreenModel.ScreenW, ScreenModel.ScreenH);
            byPos[p] = v.Name;
        }
        foreach (var v in free)
            items[v.Name] = new(0, 0, 0, 0, Detach: true);
        // 眼镜屏与其他屏排在主屏下方一行，鼠标被 ClipCursor 挡在上面
        int x = 0;
        foreach (var d in new[] { glasses! }.Concat(ds.Where(d => d.Attached && !items.ContainsKey(d.Name) && d != glasses)))
        {
            var (w, h) = d.Attached && d.W > 0 ? (d.W, d.H) : (ScreenModel.ScreenW, ScreenModel.ScreenH);
            items[d.Name] = new(x, mh, w, h);
            x += w;
        }
        return new LayoutPlan { Items = items, ScreenByPos = byPos, Glasses = glasses!.Name };
    }

    // ---------------- 缩放（DPI） ----------------
    [StructLayout(LayoutKind.Sequential)] struct LUID { public uint Low; public int High; }
    [StructLayout(LayoutKind.Sequential)]
    struct PATH_INFO { public LUID srcAdapter; public uint srcId; public uint srcModeIdx; public uint srcFlags; public fixed byte rest[52]; }
    [StructLayout(LayoutKind.Sequential)] struct MODE_INFO { public fixed byte raw[64]; }
    [StructLayout(LayoutKind.Sequential)] struct DC_HEADER { public int type; public uint size; public LUID adapter; public uint id; }
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    struct DC_SOURCE_NAME { public DC_HEADER h; [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)] public string name; }
    [StructLayout(LayoutKind.Sequential)] struct DC_GET_DPI { public DC_HEADER h; public int minRel, curRel, maxRel; }
    [StructLayout(LayoutKind.Sequential)] struct DC_SET_DPI { public DC_HEADER h; public int rel; }

    [DllImport("user32")] static extern int GetDisplayConfigBufferSizes(uint flags, out uint np, out uint nm);
    [DllImport("user32")] static extern unsafe int QueryDisplayConfig(uint flags, ref uint np, PATH_INFO* paths, ref uint nm, MODE_INFO* modes, IntPtr topo);
    [DllImport("user32")] static extern int DisplayConfigGetDeviceInfo(ref DC_SOURCE_NAME p);
    [DllImport("user32")] static extern int DisplayConfigGetDeviceInfo(ref DC_GET_DPI p);
    [DllImport("user32")] static extern int DisplayConfigSetDeviceInfo(ref DC_SET_DPI p);

    static unsafe Dictionary<string, (LUID, uint)> SourceIds()
    {
        var res = new Dictionary<string, (LUID, uint)>();
        if (GetDisplayConfigBufferSizes(2, out uint np, out uint nm) != 0) return res;   // QDC_ONLY_ACTIVE_PATHS
        var paths = new PATH_INFO[np];
        var modes = new MODE_INFO[nm];
        fixed (PATH_INFO* pp = paths) fixed (MODE_INFO* pm = modes)
            if (QueryDisplayConfig(2, ref np, pp, ref nm, pm, IntPtr.Zero) != 0) return res;
        for (int i = 0; i < np; i++)
        {
            var sn = new DC_SOURCE_NAME { h = new DC_HEADER { type = 1, size = (uint)Marshal.SizeOf<DC_SOURCE_NAME>(), adapter = paths[i].srcAdapter, id = paths[i].srcId } };
            if (DisplayConfigGetDeviceInfo(ref sn) == 0) res[sn.name] = (paths[i].srcAdapter, paths[i].srcId);
        }
        return res;
    }

    /// <summary>当前缩放%：用文档化的 GetDpiForMonitor（DPI_SCALE_GET 的 curScaleRel 在 26200 上返回垃圾值）。需进程 Per-Monitor DPI 感知</summary>
    static int? Win32GetScale(string name)
    {
        var d = Win32Enumerate().FirstOrDefault(x => x.Name == name && x.Attached);
        if (d is null) return null;
        var hmon = MonitorFromPoint(new POINT(d.X + d.W / 2, d.Y + d.H / 2), 0);
        if (hmon == IntPtr.Zero || GetDpiForMonitor(hmon, 0, out uint dx, out _) != 0) return null;
        return (int)Math.Round(dx * 100 / 96.0);
    }

    /// <summary>设置缩放百分比（就近取档位）</summary>
    static bool Win32SetScale(string name, int percent)
    {
        if (!SourceIds().TryGetValue(name, out var sid)) return false;
        var g = new DC_GET_DPI { h = new DC_HEADER { type = -3, size = (uint)Marshal.SizeOf<DC_GET_DPI>(), adapter = sid.Item1, id = sid.Item2 } };
        if (DisplayConfigGetDeviceInfo(ref g) != 0) return false;
        int rec = -g.minRel;                       // 推荐档位在表中的索引（minScaleRel 可靠）
        int target = Enumerable.Range(0, DpiValues.Length).MinBy(k => Math.Abs(DpiValues[k] - percent));
        int rel = Math.Clamp(target - rec, g.minRel, Math.Max(g.maxRel, g.minRel));
        var s = new DC_SET_DPI { h = new DC_HEADER { type = -4, size = (uint)Marshal.SizeOf<DC_SET_DPI>(), adapter = sid.Item1, id = sid.Item2 }, rel = rel };
        return DisplayConfigSetDeviceInfo(ref s) == 0;
    }

    // ---------------- 应用 ----------------
    static int Win32Stage(string name, Placement p, int? hz)
    {
        var dm = DEVMODEW.Create();
        if (p.Detach)
            dm.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT;     // 宽高 0 = 从桌面断开
        else
        {
            dm.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT;
            (dm.dmPositionX, dm.dmPositionY, dm.dmPelsWidth, dm.dmPelsHeight) = (p.X, p.Y, p.W, p.H);
            if (hz is int f) { dm.dmFields |= DM_DISPLAYFREQUENCY; dm.dmDisplayFrequency = f; }
        }
        return ChangeDisplaySettingsExW(name, ref dm, IntPtr.Zero, CDS_UPDATEREGISTRY | CDS_NORESET, IntPtr.Zero);
    }

    static int Win32Commit() => ChangeDisplaySettingsExCommit(IntPtr.Zero, IntPtr.Zero, IntPtr.Zero, 0, IntPtr.Zero);

    public static bool WaitSettle(Func<List<DisplayInfo>, bool> pred, double timeoutS = 4.0)
    {
        for (double waited = 0; waited < timeoutS; waited += 0.15)
        {
            if (pred(Enumerate())) return true;
            Backend.Delay(150);
        }
        return false;
    }

    static void Win32DisplaySwitch(string mode)
    {
        var exe = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Windows), "System32", "DisplaySwitch.exe");
        try { System.Diagnostics.Process.Start(new System.Diagnostics.ProcessStartInfo(exe, mode) { UseShellExecute = false, CreateNoWindow = true })?.WaitForExit(5000); }
        catch (Exception e) { Log.Write($"[显示] DisplaySwitch {mode} 失败: {e.Message}"); }
    }

    /// <summary>VDD 处于复制/镜像模式时切回"扩展"（镜像让核显每帧为每块 VDD 额外合成一份主屏画面，整机变卡）</summary>
    public static bool FixVddClone()
    {
        if (!Enumerate().Any(d => d.VddCloned)) return false;
        Log.Write("[显示] 虚拟屏处于镜像模式，切换为扩展");
        DisplaySwitch("/extend");
        WaitSettle(ds => !ds.Any(d => d.VddCloned), 6.0);
        return true;
    }

    /// <summary>眼镜不在"扩展"模式（例如是镜像/仅第二屏幕）→ DisplaySwitch /extend</summary>
    public static bool EnsureGlassesExtended()
    {
        static bool Ok(List<DisplayInfo> ds) => ds.Any(d => d.Role == DisplayRole.Glasses && d.Attached && !d.Primary)
                                              && FindMain(ds) is { Attached: true };
        if (Ok(Enumerate())) return true;
        if (!Enumerate().Any(d => d.Role == DisplayRole.Glasses)) return false;
        Log.Write("[显示] 眼镜不在扩展模式，切换为扩展");
        DisplaySwitch("/extend");
        return WaitSettle(Ok, 8.0);
    }

    /// <summary>按计划应用布局（不备份，备份由调用方在开虚拟屏之前做）；主屏不支持 1920×1080 时保持原分辨率。返回最终计划
    /// 产品定义"方案 A"：运行时电脑屏被切到 1920×1080 + Settings.ScalePercent（默认 125%），这样主屏和眼镜一比一；退出时按备份恢复原分辨率和缩放。
    /// 所有 Stage 先写（CDS_NORESET）再一次 Commit，避免中间状态闪屏。</summary>
    public static LayoutPlan Apply(int[] positions, int scalePercent)
    {
        FixVddClone();
        var before = Enumerate();
        var main = FindMain(before) ?? throw new SpatialException("找不到电脑屏幕");
        var pick = MachineRules.PickMainMode(main, Modes(main.Name));
        if (pick.Keep) Log.Write($"[显示] {pick.Why}，保持 {main.W}×{main.H}");
        var plan = Plan(before, positions, out var problems, (pick.W, pick.H)) ?? throw new SpatialException(string.Join("；", problems));

        // 主屏最容易失败（各电脑支持的模式不同），先单独试，不行就退回现有分辨率，不能带着错的布局往下走
        int mr = Stage(main.Name, plan.Items[main.Name], pick.Hz);
        if (mr != 0 && pick.Hz != null) mr = Stage(main.Name, plan.Items[main.Name], null);
        if (mr != 0 && !pick.Keep)
        {
            Log.Write($"[显示] 主屏切不到 1920×1080（code={mr}），保持 {main.W}×{main.H}");
            plan = Plan(before, positions, out problems, (main.W, main.H)) ?? throw new SpatialException(string.Join("；", problems));
            mr = Stage(main.Name, plan.Items[main.Name], null);
        }
        Log.Write($"[显示] {main.Name}(主屏) → {plan.Items[main.Name].W}×{plan.Items[main.Name].H}@{pick.Hz?.ToString() ?? "原刷新率"}  {(mr == 0 ? "OK" : $"失败 code={mr}")}");
        if (mr != 0) throw new SpatialException("电脑屏幕的显示设置改不了，请确认没有其他软件在控制显示设置");

        foreach (var (name, p) in plan.Items)
        {
            if (name == main.Name) continue;
            var d = before.First(x => x.Name == name);
            if (p.Detach && !d.Attached) continue;
            int r = Stage(name, p, d.Role == DisplayRole.Vdd ? 60 : null);
            Log.Write($"[显示] {name}({d.Role}) → {(p.Detach ? "断开" : $"({p.X},{p.Y}) {p.W}×{p.H}")}  {(r == 0 ? "OK" : $"失败 code={r}")}");
            if (r != 0 && d.Role == DisplayRole.Vdd && !p.Detach) throw new SpatialException("虚拟屏没能接入桌面，请重新安装 LumeSpatial");
        }
        int c = Commit();
        if (c != 0) throw new SpatialException($"应用显示布局失败 code={c}");
        if (!WaitSettle(ds => LayoutMatches(ds, plan)))
            Log.Write("[显示] 警告：布局未在 4 秒内完全到位，继续运行");
        // 接着眼镜时缩放设置后可能被 Windows 分辨率切换的收尾覆盖 → 设置后回读校验，最多重试 4 次
        foreach (var name in plan.ScreenByPos.Values)
        {
            int? got = null;
            int attempt = 0;
            for (; attempt < 4; attempt++)
            {
                SetScale(name, scalePercent);
                Backend.Delay(400);
                got = GetScale(name);
                if (got == scalePercent) break;
            }
            Log.Write($"[显示] {name} 缩放 → 目标 {scalePercent}%，实际 {got}%（尝试 {attempt + 1} 次）");
        }
        return plan;
    }

    public static bool LayoutMatches(List<DisplayInfo> ds, LayoutPlan plan) =>
        plan.Items.All(kv => ds.FirstOrDefault(d => d.Name == kv.Key) is { } d &&
            (kv.Value.Detach ? !d.Attached : d.Attached && (d.X, d.Y, d.W, d.H) == (kv.Value.X, kv.Value.Y, kv.Value.W, kv.Value.H)));

    // ---------------- 备份 / 恢复 ----------------
    static readonly JsonSerializerOptions Json = new() { WriteIndented = true };

    public static void SaveBackup()
    {
        var ds = Enumerate().Select(d => d with { Scale = d.Attached ? GetScale(d.Name) : null }).ToList();
        Directory.CreateDirectory(Paths.Data);
        File.WriteAllText(Paths.DisplayBackup, JsonSerializer.Serialize(ds, Json));
        Log.Write("[显示] 已备份原显示设置：" + Describe(ds));
    }

    public static List<DisplayInfo>? LoadBackup()
    {
        try { return File.Exists(Paths.DisplayBackup) ? JsonSerializer.Deserialize<List<DisplayInfo>>(File.ReadAllText(Paths.DisplayBackup)) : null; }
        catch (Exception e) { Log.Write("[显示] 备份读取失败: " + e.Message); return null; }
    }

    public static bool HasBackup => File.Exists(Paths.DisplayBackup);

    /// <summary>备份里的哪些屏可以恢复、现在叫什么（v1.0.7 修 KI-15）。设备名 \\.\DISPLAYn 不代表同一台显示器：
    /// 备份里 DISPLAY2 是眼镜，换接显示器后 DISPLAY2 可能是别的屏，不能把眼镜的设置套上去。
    /// 规则：名称和硬件 ID 都对得上才恢复；名称变了但硬件 ID 只对应一台 → 按新名称恢复；其余跳过。虚拟屏不恢复</summary>
    public static List<DisplayInfo> RestoreTargets(IEnumerable<DisplayInfo> backup, IReadOnlyCollection<DisplayInfo> current)
    {
        var res = new List<DisplayInfo>();
        foreach (var d in backup.Where(d => d.Role != DisplayRole.Vdd))
        {
            if (current.Any(c => c.Name == d.Name && c.HwId == d.HwId)) { res.Add(d); continue; }
            var sameHw = current.Where(c => c.HwId == d.HwId).ToList();
            if (sameHw.Count == 1) res.Add(d with { Name = sameHw[0].Name });
        }
        return res;
    }

    /// <summary>按备份恢复分辨率/位置/缩放；虚拟屏全部从桌面断开（不戴眼镜时窗口不会丢在看不见的屏上）。无备份时只断开虚拟屏</summary>
    public static bool Restore()
    {
        var bk = LoadBackup();
        FixVddClone();                       // 镜像模式下 VDD 不是独立输出，无法单独断开 → 先切回扩展
        var cur = Enumerate().ToDictionary(d => d.Name);
        bool ok = true;
        var targets = bk == null ? new List<DisplayInfo>() : RestoreTargets(bk, cur.Values.ToList());
        if (bk != null)
        {
            var skipped = bk.Where(d => d.Role != DisplayRole.Vdd && !targets.Any(t => t.HwId == d.HwId)).Select(d => $"{d.Name}({d.HwId})").ToList();
            if (skipped.Count > 0) Log.Write("[显示] 这些屏现在不在，跳过恢复：" + string.Join("、", skipped));
        }
        foreach (var d in targets)
        {
            var place = d.Attached ? new Placement(d.X, d.Y, d.W, d.H) : new Placement(0, 0, 0, 0, true);
            int? hz = d.Attached && d.Hz > 0 ? d.Hz : null;
            int r = Stage(d.Name, place, hz);
            if (r != 0 && hz != null) r = Stage(d.Name, place, null);      // 原刷新率设不回去：分辨率和位置更重要
            ok &= r == 0;
        }
        foreach (var d in cur.Values.Where(d => d.Role == DisplayRole.Vdd && d.Attached))
            ok &= Stage(d.Name, new Placement(0, 0, 0, 0, true), null) == 0;
        ok &= Commit() == 0;
        Backend.Delay(800);
        if (bk != null)
        {
            foreach (var d in targets.Where(d => d.Scale is not null && d.Attached))
                SetScale(d.Name, d.Scale!.Value);
            // 没恢复成功就留着备份，下次启动再试；原来不管成败都删，电脑就永远回不到原来的设置了
            if (ok) { try { File.Move(Paths.DisplayBackup, Paths.DisplayBackupRestored, true); } catch { } }
        }
        if (FixVddClone())                   // 断开后被系统重新拉进镜像模式 → 再断一次
        {
            foreach (var d in Enumerate().Where(d => d.Role == DisplayRole.Vdd && d.Attached))
                Stage(d.Name, new Placement(0, 0, 0, 0, true), null);
            Commit();
        }
        Log.Write("[显示] 已恢复原显示设置" + (ok ? "" : "（部分项失败）"));
        return ok;
    }

    /// <summary>关闭虚拟屏后复核：真实屏位置/分辨率应与启动前一致，不一致按备份再恢复一次</summary>
    public static bool VerifyRestored()
    {
        List<DisplayInfo>? bk;
        try { bk = File.Exists(Paths.DisplayBackupRestored) ? JsonSerializer.Deserialize<List<DisplayInfo>>(File.ReadAllText(Paths.DisplayBackupRestored)) : null; }
        catch { return true; }
        if (bk is null) return true;
        var all = Enumerate();
        var now = all.Where(d => d.Attached).ToDictionary(d => d.Name);
        var bad = RestoreTargets(bk, all).Where(d => d.Attached && now.TryGetValue(d.Name, out var n) && (n.X, n.Y, n.W, n.H) != (d.X, d.Y, d.W, d.H)).ToList();
        if (bad.Count == 0) return true;
        Log.Write("[显示] 复核：布局未恢复 " + string.Join(",", bad.Select(b => b.Name)) + " → 再恢复一次");
        foreach (var d in bad) Stage(d.Name, new Placement(d.X, d.Y, d.W, d.H), d.Hz > 0 ? d.Hz : null);
        Commit();
        Backend.Delay(800);
        foreach (var d in bad.Where(d => d.Scale is not null)) SetScale(d.Name, d.Scale!.Value);
        return false;
    }

    /// <summary>兜底：确保有一块"真"屏（非眼镜、非虚拟屏）接入桌面，防止退出后笔记本黑屏（测试版 2026-10-12 同事电脑事故）</summary>
    public static bool EnsurePcScreen()
    {
        static bool PcOn(List<DisplayInfo> ds) => ds.Any(d => d.Attached && d.Role is DisplayRole.Main or DisplayRole.Other);
        var ds = Enumerate();
        if (PcOn(ds) || ds.Any(d => d.Attached && d.Role == DisplayRole.Glasses)) return true;
        foreach (var mode in new[] { "/extend", "/internal" })
        {
            Log.Write($"[显示] 电脑屏幕没有亮，执行 DisplaySwitch {mode}");
            DisplaySwitch(mode);
            if (WaitSettle(PcOn, 6.0)) return true;
        }
        return false;
    }

    public static string Describe(IEnumerable<DisplayInfo> ds) =>
        string.Join(" | ", ds.Select(d => $"{d.Name} {d.Role} {d.HwId} " +
            (d.Attached ? $"({d.X},{d.Y}) {d.W}×{d.H}@{d.Hz}{(d.Scale is int s ? $" {s}%" : "")}" : "未接入") + (d.Primary ? " 主" : "")));
}

public sealed class SpatialException(string message) : Exception(message);
