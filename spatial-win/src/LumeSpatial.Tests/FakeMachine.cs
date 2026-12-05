// 模拟电脑：按真实 Windows 的规则接受或拒绝显示设置，这样不同电脑的情况不用硬件也能测。
// 测试程序启动时自动把文件目录和显示接口都替换掉，任何测试都不可能碰到真实屏幕或真实用户数据。
using System.Runtime.CompilerServices;
using LumeSpatial.Core;

namespace LumeSpatial.Tests;

static class TestGuard
{
    [ModuleInitializer]
    internal static void Init()
    {
        Paths.RootOverride = Path.Combine(Path.GetTempPath(), "SpatialTests_" + Environment.ProcessId);
        DisplayTopology.Backend = new ForbiddenBackend();
    }
}

/// <summary>没换模拟电脑就调用显示接口 → 直接报错，防止测试改到开发者自己的屏幕</summary>
sealed class ForbiddenBackend : IDisplayBackend
{
    static Exception No() => new InvalidOperationException("测试没有设置模拟电脑，禁止访问真实显示器");
    public List<DisplayInfo> Enumerate() => throw No();
    public HashSet<(int w, int h, int hz)> Modes(string name) => throw No();
    public string? MonitorName(string name) => throw No();
    public int? GetScale(string name) => throw No();
    public bool SetScale(string name, int percent) => throw No();
    public int Stage(string name, Placement p, int? hz) => throw No();
    public int Commit() => throw No();
    public void DisplaySwitch(string mode) => throw No();
    public void Delay(int ms) => throw No();
}

public sealed class FakeMonitor
{
    public required string Name, HwId;
    public bool Primary, Attached = true, IsGlasses, IsVdd, RejectAllModes, ScaleLocked;
    public int X, Y, W, H, Hz = 60, Scale = 100;
    public string? EdidName;
    public List<(int w, int h, int hz)> Modes = new();
    public bool Rotated => H > W;
    public FakeMonitor Clone() => (FakeMonitor)MemberwiseClone();
}

public sealed class FakeMachine : IDisplayBackend
{
    public readonly string Title;
    public readonly List<FakeMonitor> Monitors;
    readonly Dictionary<string, (Placement p, int? hz)> _staged = new();
    public readonly List<string> Calls = new();
    public bool CommitFails;

    public FakeMachine(string title, params FakeMonitor[] monitors) { Title = title; Monitors = monitors.ToList(); }
    public override string ToString() => Title;
    public FakeMonitor Get(string name) => Monitors.First(m => m.Name == name);

    public List<DisplayInfo> Enumerate() => Monitors.Select(m => new DisplayInfo(m.Name, m.HwId,
        m.IsGlasses ? DisplayRole.Glasses : m.IsVdd ? DisplayRole.Vdd : m.Primary ? DisplayRole.Main : DisplayRole.Other,
        m.Primary, m.Attached, m.Attached ? m.X : 0, m.Attached ? m.Y : 0, m.Attached ? m.W : 0, m.Attached ? m.H : 0, m.Attached ? m.Hz : 0)).ToList();

    public HashSet<(int w, int h, int hz)> Modes(string name) => Get(name).Modes.ToHashSet();
    public string? MonitorName(string name) => Get(name).EdidName;
    public int? GetScale(string name) => Monitors.FirstOrDefault(m => m.Name == name && m.Attached)?.Scale;

    public bool SetScale(string name, int percent)
    {
        var m = Get(name);
        if (m.ScaleLocked) return false;
        m.Scale = percent;
        return true;
    }

    /// <summary>和 Windows 一样：模式不支持就返回 -2（DISP_CHANGE_BADMODE），不会改变任何东西</summary>
    public int Stage(string name, Placement p, int? hz)
    {
        var m = Get(name);
        Calls.Add($"stage {name} {p.W}x{p.H}@{hz}");
        if (!p.Detach)
        {
            if (m.RejectAllModes && (p.W, p.H) != (m.W, m.H)) return -2;
            bool ok = m.Modes.Any(x => x.w == p.W && x.h == p.H && (hz == null || x.hz == hz));
            if (!ok && !(m.Attached && (p.W, p.H) == (m.W, m.H) && (hz == null || hz == m.Hz))) return -2;
        }
        _staged[name] = (p, hz);
        return 0;
    }

    public int Commit()
    {
        Calls.Add("commit");
        if (CommitFails) return -1;
        foreach (var (name, (p, hz)) in _staged)
        {
            var m = Get(name);
            if (p.Detach) { m.Attached = false; continue; }
            (m.Attached, m.X, m.Y, m.W, m.H) = (true, p.X, p.Y, p.W, p.H);
            if (hz is int f) m.Hz = f;
        }
        _staged.Clear();
        return 0;
    }

    public void DisplaySwitch(string mode)
    {
        Calls.Add("switch " + mode);
        if (mode != "/extend") return;
        foreach (var m in Monitors.Where(m => m.IsGlasses)) { m.Attached = true; m.Primary = false; if (m.W == 0) (m.W, m.H) = (1920, 1080); }
        var pc = Monitors.FirstOrDefault(m => !m.IsGlasses && !m.IsVdd);
        if (pc != null) { pc.Attached = true; if (!Monitors.Any(m => m.Primary)) pc.Primary = true; }
    }

    public void Delay(int ms) { }

    /// <summary>真实屏幕的状态（比较"恢复得对不对"用）</summary>
    public List<string> RealState() => Monitors.Where(m => !m.IsVdd).Select(m => $"{m.Name} {m.Attached} {m.X},{m.Y} {m.W}x{m.H}@{m.Hz} {m.Scale}%").ToList();
    public void Unplug(string name) => Monitors.RemoveAll(m => m.Name == name);
}

public static class Machines
{
    static readonly (int, int, int)[] Fhd60 = { (1920, 1080, 60) };
    static FakeMonitor Glasses(string name = @"D2", int x = 1920) => new()
        { Name = name, HwId = "GLS0001", IsGlasses = true, X = x, W = 1920, H = 1080, Scale = 100, Modes = Fhd60.ToList() };
    static FakeMonitor Vdd(string name) => new()
        { Name = name, HwId = "MTT1337", IsVdd = true, Attached = false, W = 0, H = 0, Modes = Fhd60.ToList() };
    static FakeMonitor Pc(string hw, int w, int h, int hz, int scale, params (int, int, int)[] modes) => new()
        { Name = "D1", HwId = hw, Primary = true, W = w, H = h, Hz = hz, Scale = scale, Modes = modes.Append((w, h, hz)).Distinct().ToList() };
    static FakeMachine M(string title, FakeMonitor pc, params FakeMonitor[] rest)
    {
        var list = new List<FakeMonitor> { pc };
        list.AddRange(rest);
        list.Add(Vdd("D8"));
        list.Add(Vdd("D9"));
        return new FakeMachine(title, list.ToArray());
    }

    /// <summary>有代表性的电脑配置。每发现一种出问题的电脑就加一台，它就永远被测试覆盖了</summary>
    public static IEnumerable<FakeMachine> All()
    {
        yield return M("开发机：AMD 核显本 2560×1600 150%", Pc("LEN8292", 2560, 1600, 60, 150, (1920, 1080, 60), (1920, 1200, 60)), Glasses(x: 2560));
        yield return M("普通办公本 1080p 100%", Pc("AUO1234", 1920, 1080, 60, 100), Glasses());
        yield return M("游戏本 1080p 只有 144/165Hz，没有 60Hz", Pc("BOE2000", 1920, 1080, 165, 125, (1920, 1080, 144)), Glasses());
        yield return M("4K 屏 200%", Pc("SHP1500", 3840, 2160, 60, 200, (1920, 1080, 60)), Glasses(x: 3840));
        yield return M("OLED 2880×1800 只有 120Hz，没有 1080p 模式", Pc("SDC4100", 2880, 1800, 120, 200), Glasses(x: 2880));
        yield return M("竖屏主屏 1080×1920", Pc("DEL5000", 1080, 1920, 60, 100), Glasses(x: 1080));
        yield return M("驱动拒绝切分辨率（模式列表里有也切不了）", new FakeMonitor { Name = "D1", HwId = "LGD0001", Primary = true, W = 2560, H = 1440, Scale = 125, RejectAllModes = true, Modes = new() { (2560, 1440, 60), (1920, 1080, 60) } }, Glasses(x: 2560));
        yield return M("缩放改不了（被策略或驱动锁定）", new FakeMonitor { Name = "D1", HwId = "AUO9000", Primary = true, W = 2560, H = 1440, Scale = 150, ScaleLocked = true, Modes = new() { (2560, 1440, 60), (1920, 1080, 60) } }, Glasses(x: 2560));
        yield return M("笔记本 + 外接显示器 + 眼镜", Pc("LEN8292", 2560, 1600, 60, 150, (1920, 1080, 60)),
            new FakeMonitor { Name = "D3", HwId = "HWV6E4E", X = 2560, W = 1920, H = 1080, Scale = 100, Modes = Fhd60.ToList() }, Glasses(x: 4480));
        yield return M("外接屏是主屏，笔记本屏在左边（负坐标）", Pc("DEL6000", 2560, 1440, 144, 100, (1920, 1080, 60)),
            new FakeMonitor { Name = "D3", HwId = "AUO1234", X = -1920, W = 1920, H = 1080, Scale = 125, Modes = Fhd60.ToList() }, Glasses(x: 2560));
        yield return M("装了向日葵、Virtual Desktop 等虚拟显示器", Pc("LEN8292", 2560, 1600, 60, 150, (1920, 1080, 60)),
            new FakeMonitor { Name = "D4", HwId = "ORAY001", X = 2560, W = 1920, H = 1080, Scale = 100, Modes = Fhd60.ToList() },
            new FakeMonitor { Name = "D5", HwId = "VDM0001", Attached = false, W = 0, H = 0, Modes = Fhd60.ToList() }, Glasses(x: 4480));
    }

    public static FakeMachine ByTitle(string part) => All().First(m => m.Title.Contains(part));
    public static IEnumerable<object[]> Theory() => All().Select(m => new object[] { m.Title });
}
