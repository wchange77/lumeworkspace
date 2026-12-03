// 兼容性矩阵：每台模拟电脑 × 每种屏数，都要能开起来，并且退出后真实屏幕完全恢复（产品定义第七节"能恢复"）。
// 发现新的问题电脑时，在 Machines.All() 加一台，就不会再出现同样的问题。
using LumeSpatial.Core;
using Xunit;

namespace LumeSpatial.Tests;

[CollectionDefinition("display", DisableParallelization = true)]
public class DisplayCollection { }

[Collection("display")]
public class MachineMatrixTests : IDisposable
{
    public MachineMatrixTests()
    {
        Directory.CreateDirectory(Paths.Data);
        if (File.Exists(Paths.DisplayBackup)) File.Delete(Paths.DisplayBackup);
        if (File.Exists(Paths.DisplayBackupRestored)) File.Delete(Paths.DisplayBackupRestored);
    }

    public void Dispose() => DisplayTopology.Backend = new ForbiddenBackend();

    static FakeMachine Use(string title)
    {
        var m = Machines.ByTitle(title);
        DisplayTopology.Backend = m;
        return m;
    }

    public static IEnumerable<object[]> MachineAndCount() =>
        from t in Machines.All().Select(m => m.Title)
        from positions in new[] { new[] { 0 }, new[] { 0, 1 }, new[] { -1, 0 }, new[] { -1, 0, 1 } }
        select new object[] { t, positions };

    [Theory, MemberData(nameof(MachineAndCount))]
    public void OpensAndRestoresExactly(string title, int[] positions)
    {
        var m = Use(title);
        var before = m.RealState();

        DisplayTopology.SaveBackup();
        foreach (var v in m.Monitors.Where(x => x.IsVdd)) v.Attached = false;
        var plan = DisplayTopology.Apply(positions, 125);

        // 开起来之后：主屏在原点、副屏紧贴主屏、眼镜在第二行，互相不重叠
        var main = m.Get(plan.ScreenByPos[0]);
        Assert.Equal((0, 0), (main.X, main.Y));
        foreach (var (pos, name) in plan.ScreenByPos.Where(kv => kv.Key != 0))
        {
            var s = m.Get(name);
            Assert.True(s.Attached);
            Assert.Equal(pos > 0 ? main.W : -1920, s.X);
            Assert.Equal(0, s.Y);
        }
        var glasses = m.Get(plan.Glasses);
        Assert.True(glasses.Y >= main.H, "眼镜屏必须在主屏下方，鼠标才进不去");
        AssertNoOverlap(m);
        Assert.True(DisplayTopology.LayoutMatches(m.Enumerate(), plan), "应用后布局应该和计划一致，否则会不停重排、屏幕闪");

        // 退出：真实屏幕必须和开启前一模一样，虚拟屏全部断开，备份被消费掉
        Assert.True(DisplayTopology.Restore());
        Assert.Equal(before, m.RealState());
        Assert.DoesNotContain(m.Monitors, x => x.IsVdd && x.Attached);
        Assert.False(DisplayTopology.HasBackup);
    }

    [Theory, MemberData(nameof(Machines.Theory), MemberType = typeof(Machines))]
    public void RecoversWhenGlassesWereUnpluggedDuringCrash(string title)
    {
        // 程序崩溃时眼镜也拔了：剩下的屏幕仍要恢复，不能因为少一块屏就失败
        var m = Use(title);
        var realBefore = m.Monitors.Where(x => !x.IsVdd && !x.IsGlasses).Select(x => x.Name + x.W + "x" + x.H + "@" + x.X + "," + x.Y + x.Scale).ToList();
        DisplayTopology.SaveBackup();
        DisplayTopology.Apply(new[] { 0, 1 }, 125);
        m.Unplug(m.Monitors.First(x => x.IsGlasses).Name);

        Assert.True(DisplayTopology.Restore());
        Assert.Equal(realBefore, m.Monitors.Where(x => !x.IsVdd).Select(x => x.Name + x.W + "x" + x.H + "@" + x.X + "," + x.Y + x.Scale).ToList());
    }

    [Theory, MemberData(nameof(Machines.Theory), MemberType = typeof(Machines))]
    public void MoreScreensThenFewerKeepsLayoutValid(string title)
    {
        // 运行中 1→2→3→2→1 块屏（产品定义 5.3）
        var m = Use(title);
        var before = m.RealState();
        DisplayTopology.SaveBackup();
        foreach (var positions in new[] { new[] { 0 }, new[] { 0, 1 }, new[] { -1, 0, 1 }, new[] { 0, 1 }, new[] { 0 } })
        {
            var plan = DisplayTopology.Apply(positions, 125);
            Assert.True(DisplayTopology.LayoutMatches(m.Enumerate(), plan));
            AssertNoOverlap(m);
            Assert.Equal(positions.Length - 1, plan.ScreenByPos.Keys.Count(k => k != 0));
        }
        DisplayTopology.Restore();
        Assert.Equal(before, m.RealState());
    }

    static void AssertNoOverlap(FakeMachine m)
    {
        var on = m.Monitors.Where(x => x.Attached).ToList();
        for (int i = 0; i < on.Count; i++)
            for (int j = i + 1; j < on.Count; j++)
            {
                var (a, b) = (on[i], on[j]);
                bool overlap = a.X < b.X + b.W && b.X < a.X + a.W && a.Y < b.Y + b.H && b.Y < a.Y + a.H;
                Assert.False(overlap, $"{a.Name} 和 {b.Name} 重叠");
            }
    }

    // ---------------- 具体电脑的具体问题 ----------------
    [Fact]
    public void HighRefreshLaptopWithoutSixtyHzUsesClosestRefresh()
    {
        var m = Use("游戏本");
        DisplayTopology.SaveBackup();
        DisplayTopology.Apply(new[] { 0, 1 }, 125);
        Assert.Equal(144, m.Get("D1").Hz);
        Assert.Equal(1920, m.Get("D1").W);
    }

    [Fact]
    public void DriverThatRefusesModeFallsBackToCurrentResolution()
    {
        var m = Use("驱动拒绝");
        DisplayTopology.SaveBackup();
        var plan = DisplayTopology.Apply(new[] { 0, 1 }, 125);
        Assert.Equal(2560, m.Get("D1").W);
        Assert.Equal(2560, m.Get(plan.ScreenByPos[1]).X);   // 副屏要贴着真实宽度排，不能按 1920 排而重叠
    }

    [Fact]
    public void FailedRestoreKeepsBackupForNextTry()
    {
        var m = Use("开发机");
        DisplayTopology.SaveBackup();
        DisplayTopology.Apply(new[] { 0, 1 }, 125);
        m.CommitFails = true;
        Assert.False(DisplayTopology.Restore());
        Assert.True(DisplayTopology.HasBackup, "恢复失败时必须留着备份，否则这台电脑再也回不到原来的设置");
        m.CommitFails = false;
        Assert.True(DisplayTopology.Restore());
        Assert.Equal(2560, m.Get("D1").W);
    }

    [Fact]
    public void RestoreWorksWhenOriginalRefreshRateIsGone()
    {
        // 拔了扩展坞、更新了显卡驱动后，原来的刷新率可能没有了：分辨率和位置还是要恢复
        var m = Use("开发机");
        DisplayTopology.SaveBackup();
        DisplayTopology.Apply(new[] { 0, 1 }, 125);
        var main = m.Get("D1");
        main.Modes.RemoveAll(x => x == (2560, 1600, 60));
        main.Modes.Add((2560, 1600, 165));
        Assert.True(DisplayTopology.Restore());
        Assert.Equal((2560, 1600), (main.W, main.H));
        Assert.False(DisplayTopology.HasBackup);
    }

    [Fact]
    public void GlassesInMirrorModeGetExtended()
    {
        var m = Use("普通办公本");
        var g = m.Monitors.First(x => x.IsGlasses);
        (g.Attached, g.W, g.H) = (false, 0, 0);
        Assert.True(DisplayTopology.EnsureGlassesExtended());
        Assert.Contains("switch /extend", m.Calls);
        Assert.True(g.Attached);
    }

    [Fact]
    public void NormalExternalMonitorIsNotReportedAsUnsupportedGlasses()
    {
        var m = Use("笔记本 + 外接");
        m.Get("D3").EdidName = "SSN-24";
        Assert.Null(DisplayTopology.FindUnsupportedGlasses(m.Enumerate()));
    }

    [Fact]
    public void OtherBrandGlassesAreReported()
    {
        var m = Use("笔记本 + 外接");
        m.Get("D3").EdidName = "XREAL Air 2";
        Assert.Equal("XREAL Air 2", DisplayTopology.FindUnsupportedGlasses(m.Enumerate()));
    }
}

public class MachineRuleTests
{
    static DisplayInfo Mon(int w, int h) => new("D1", "X", DisplayRole.Main, true, true, 0, 0, w, h, 60);

    [Fact]
    public void Prefers60HzWhenAvailable() =>
        Assert.Equal(60, MachineRules.PickMainMode(Mon(2560, 1600), new[] { (1920, 1080, 144), (1920, 1080, 60), (1920, 1080, 48) }).Hz);

    [Fact]
    public void PortraitKeepsCurrentMode() =>
        Assert.True(MachineRules.PickMainMode(Mon(1080, 1920), new[] { (1920, 1080, 60) }).Keep);

    [Theory]
    [InlineData("AMD Radeon(TM) Graphics", 0x1002u, 4L << 30, false)]    // Ryzen 核显，BIOS 划了 4GB
    [InlineData("AMD Radeon Graphics", 0x1002u, 2L << 30, false)]
    [InlineData("AMD Radeon 780M Graphics", 0x1002u, 4L << 30, false)]
    [InlineData("AMD Radeon RX 6700M", 0x1002u, 10L << 30, true)]
    [InlineData("NVIDIA GeForce RTX 4060 Laptop GPU", 0x10DEu, 8L << 30, true)]
    [InlineData("NVIDIA GeForce MX350", 0x10DEu, 1L << 30, false)]       // 入门独显，显存太小，按 2 块屏推荐
    [InlineData("Intel(R) UHD Graphics", 0x8086u, 128L << 20, false)]
    [InlineData("Intel(R) Arc(TM) Graphics", 0x8086u, 2L << 30, false)]  // Ultra 系列核显也叫 Arc
    [InlineData("Intel(R) Arc(TM) A770 Graphics", 0x8086u, 16L << 30, true)]
    [InlineData("Virtual Desktop Monitor", 0u, 0L, false)]
    public void GpuClassification(string name, uint vendor, long bytes, bool discrete) =>
        Assert.Equal(discrete, MachineRules.IsDiscreteGpu(name, vendor, bytes));

    [Theory]
    [InlineData(new[] { @"Root\MttVDD" }, "{4d36e968}\\0003", true)]
    [InlineData(new[] { @"ROOT\MTTVDD" }, "{4d36e968}\\0003", true)]
    [InlineData(new[] { @"Root\MttVDD" }, "", false)]                    // 设备建了但驱动没装上
    [InlineData(new[] { @"Root\OrayIddDriver" }, "{4d36e968}\\0000", false)]
    public void VddDetection(string[] ids, string driver, bool expected) =>
        Assert.Equal(expected, MachineRules.IsBoundVddDevice(ids, driver));

    [Fact]
    public void RelayoutLimiterEventuallyStopsForGood()
    {
        var l = new RelayoutLimiter();
        var t = DateTime.UtcNow;
        int allowed = 0;
        for (int i = 0; i < 1000; i++) { if (l.Allow(t)) allowed++; t = t.AddSeconds(1); }
        Assert.True(l.GaveUp);
        Assert.InRange(allowed, 5, 12);
        l.Reset();
        Assert.True(l.Allow(t));
    }

    [Fact]
    public void FitSlotKeepsOneToOneForNormalScreen() =>
        Assert.Equal((0f, 0f, 1920f, 1080f, 1f), ScreenModel.FitSlot(1920, 1080));

    [Theory]
    [InlineData(2560, 1600)]
    [InlineData(3840, 2160)]
    [InlineData(1080, 1920)]
    [InlineData(1280, 720)]
    public void FitSlotStaysInsideSlotAndKeepsAspect(int w, int h)
    {
        var f = ScreenModel.FitSlot(w, h);
        Assert.InRange(f.X, 0, 1920);
        Assert.InRange(f.Y, 0, 1080);
        Assert.True(f.X + f.W <= 1920.5f && f.Y + f.H <= 1080.5f);
        Assert.Equal(w / (float)h, f.W / f.H, 2);
    }
}
