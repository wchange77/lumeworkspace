// 无设备回归测试：转头算法用例翻译自测试版 test_dual_screen.py（行为规格，Mac 版同名算法也按它对齐）；
// 布局规划、屏数规则按产品定义 V1 第五节。
// 只测纯函数（HeadMath / ScreenModel / DisplayTopology.Plan），不碰真实显示器、驱动、眼镜；硬件相关流程靠实机测试清单。
// 运行：dotnet test src\LumeSpatial.Tests（2026-11-02 共 31 项全过）。改转头参数或布局规则时先改/加这里的用例。
using LumeSpatial.Core;
using Xunit;

namespace LumeSpatial.Tests;

public class HeadMathTests
{
    static readonly double Gain = 1920 / HeadMath.HfovFromDiag(47.0);
    const double Canvas2 = 1920 + 40 + 1920;

    [Fact] public void Fov47DiagIsAbout41_5Horizontal() => Assert.InRange(HeadMath.HfovFromDiag(47.0), 41.2, 41.8);
    [Fact] public void GainAbout46PxPerDegree() => Assert.InRange(Gain, 45, 47.5);

    [Fact]
    public void MapperDirectionsAndClamp()
    {
        var m = new ViewportMapper(Canvas2, 1920, Gain);
        m.Recenter(10.0);
        Assert.Equal(0, m.Update(10.0));                                         // 正视 = 主屏
        int x20 = m.Update(-10.0);                                               // 右转 20°
        Assert.True(Math.Abs(x20 - 20 * Gain) <= m.Backlash * Gain + 1, $"x={x20}");
        Assert.Equal(0, m.Update(80.0));                                         // 左转超出 → 钳在主屏
        Assert.Equal((int)m.Travel, m.Update(-120.0));                           // 右转超出 → 钳在副屏
        m.Recenter(-5.0, m.Travel);
        Assert.Equal((int)m.Travel, m.Update(-5.0));                             // 当前朝向 = 副屏
    }

    [Fact]
    public void SubPixelJitterDoesNotMove()
    {
        var m = new ViewportMapper(Canvas2, 1920, Gain);
        m.Recenter(0.0);
        int b = m.Update(-10.0);
        var outs = new[] { 0.3, -0.3, 0.2, -0.2, 0.0 }.Select(d => m.Update(-10.0 + d / Gain)).ToHashSet();
        Assert.Equal(new HashSet<int> { b }, outs);
    }

    [Theory]
    [InlineData(0.05)]
    [InlineData(1.0)]
    public void StillHeadZeroMovementFor20s(double deadzone)
    {
        const double dt = 1 / 60.0;
        for (int seed = 0; seed < 5; seed++)
        {
            var rnd = new Random(seed);
            var f = new OneEuroFilter(0.4, 0.08);
            var m = new ViewportMapper(Canvas2, 1920, Gain, 1.0, deadzone);
            m.Recenter(30.0, 500);
            var outs = Enumerable.Range(0, 1200).Select(_ => m.Update(f.Step(30.0 + (rnd.NextDouble() * 0.16 - 0.08), dt))).ToList();
            Assert.Equal(0, outs.Skip(120).Zip(outs.Skip(121)).Count(p => p.First != p.Second));
        }
    }

    [Fact]
    public void NaturalSway1DegreeDoesNotMoveWithDeadzone()
    {
        // 人戴着不动也会自然晃约 1°（Mac v0.3 朋友反馈"一直抖"）：死区 1° 时画面不动
        const double dt = 1 / 60.0;
        var f = new OneEuroFilter(0.4, 0.08);
        var m = new ViewportMapper(Canvas2, 1920, Gain, 1.0, 1.0);
        m.Recenter(0, 0);
        var outs = Enumerable.Range(0, 1200).Select(i => m.Update(f.Step(0.45 * Math.Sin(i * dt * 2 * Math.PI * 0.3), dt))).ToList();
        Assert.Equal(0, outs.Skip(120).Distinct().Count() - 1);
    }

    [Fact]
    public void FilterTracksFastTurn()
    {
        const double dt = 1 / 60.0;
        var f = new OneEuroFilter(0.4, 0.08);
        f.Step(0, dt);
        double yaw = 0, lag = 0;
        for (int i = 0; i < 60; i++) { yaw -= 100 * dt; lag = yaw - f.Step(yaw, dt); }
        Assert.True(Math.Abs(lag) < 2.0, $"lag={lag:F2}");                    // 100°/s 转头稳态滞后 < 2°
    }

    [Fact]
    public void FilterCrosses180ShortestPath()
    {
        var f = new OneEuroFilter(0.4, 0.08);
        f.Step(179.0, 1 / 60.0);
        Assert.True(Math.Abs(HeadMath.Wrap180(f.Step(-179.0, 1 / 60.0) - 179.0)) < 3);
    }

    static byte[] Pkt(double w, double x, double y, double z)
    {
        var b = new byte[50];
        b[0] = 3;
        int i = 4;
        foreach (var v in new[] { w, x, y, z })
        {
            System.Buffers.Binary.BinaryPrimitives.WriteInt32BigEndian(b.AsSpan(i, 4), (int)Math.Round(v * (1 << 30)));
            i += 4;
        }
        return b;
    }

    [Fact]
    public void RealRecordedPacketParses()
    {
        var real = Convert.FromHexString("03240200372ba98003646 1a80195b060203c8800 00000d0a00c5".Replace(" ", "") + new string('0', 48));
        Assert.NotNull(HeadMath.QuatQ30Yaw(real));
    }

    [Fact]
    public void RecordedRightTurnDecreasesYawAbout20()
    {
        double front = HeadMath.QuatQ30Yaw(Pkt(0.682, 0.300, 0.300, 0.597))!.Value;
        double right = HeadMath.QuatQ30Yaw(Pkt(0.776, 0.343, 0.223, 0.480))!.Value;
        Assert.InRange(right - front, -22, -17);
    }

    [Fact] public void NonUnitQuaternionRejected() => Assert.Null(HeadMath.QuatQ30Yaw(Pkt(0.4, 0, 0, 0.1)));

    [Fact]
    public void SpinGlassesOffThenWearAgain()
    {
        // 摘下眼镜转几圈再戴回（测试版 2026-10-10 佩戴 bug 回归）
        const double dt = 1 / 60.0;
        var f = new OneEuroFilter(0.4, 0.08);
        var m = new ViewportMapper(Canvas2, 1920, Gain);
        double dev = 100, y = f.Step(dev, dt);
        m.Recenter(y, 0);
        for (int i = 0; i < 1500; i++) { dev = HeadMath.Wrap180(dev + 0.84); y = f.Step(dev, dt); m.Update(y); }
        Assert.InRange(y, -180, 180);
        int xf = 0, xr = 0;
        for (int i = 0; i < 600; i++) xf = m.Update(f.Step(100.0, dt));
        Assert.Equal(0, xf);
        for (int i = 0; i < 600; i++) xr = m.Update(f.Step(55.0, dt));
        Assert.Equal((int)m.Travel, xr);
    }

    [Fact]
    public void Near180Boundary()
    {
        var m = new ViewportMapper(Canvas2, 1920, Gain);
        m.Recenter(170.0, 0);
        Assert.True(Math.Abs(m.Update(150.0) - 20 * Gain) <= m.Backlash * Gain + 1);
        Assert.Equal(0, m.Update(-170.0));
    }

    [Fact]
    public void InvalidAngles()
    {
        Assert.False(HeadMath.ValidAngle(-1.87e35));
        Assert.False(HeadMath.ValidAngle(double.NaN));
        Assert.True(HeadMath.ValidAngle(-42.0));
    }

    [Fact]
    public void ThreeScreensLegacyCanvas()
    {
        var m3 = new ViewportMapper(1920 * 3 + 40 * 2, 1920, Gain);
        m3.Recenter(0.0, 1960);
        Assert.Equal(1960, m3.Update(0.0));
        Assert.Equal(0, m3.Update(50.0));
        Assert.Equal(3920, m3.Update(-50.0));
    }
}

public class ScreenModelTests
{
    [Fact]
    public void PositionsPerCount()
    {
        Assert.Equal(new[] { 0 }, ScreenModel.Positions(1, Side.Right));
        Assert.Equal(new[] { 0, 1 }, ScreenModel.Positions(2, Side.Right));
        Assert.Equal(new[] { -1, 0 }, ScreenModel.Positions(2, Side.Left));
        Assert.Equal(new[] { -1, 0, 1 }, ScreenModel.Positions(3, Side.Left));
    }

    [Fact]
    public void ThreeToTwoRemovesLeft()
    {
        Assert.Equal((2, Side.Right), ScreenModel.ChangeCount(3, Side.Left, 2));
        Assert.Equal((3, Side.Left), ScreenModel.ChangeCount(2, Side.Left, 3));
        Assert.Equal((1, Side.Left), ScreenModel.ChangeCount(2, Side.Left, 1));
        Assert.Equal((3, Side.Right), ScreenModel.ChangeCount(3, Side.Right, 9));   // 最多 3 块
        Assert.Equal((1, Side.Right), ScreenModel.ChangeCount(1, Side.Right, 0));   // 最少 1 块
    }

    [Fact]
    public void CanvasHasBlankMarginBothSides()
    {
        var c = new ScreenCanvas(new[] { -1, 0, 1 });
        Assert.Equal(1960, c.X(-1));                 // 左边留一块屏宽的空白
        Assert.Equal(3920, c.X(0));
        Assert.Equal(5 * 1960 - 40, c.Width);
        Assert.Equal(0, new ScreenCanvas(new[] { 0 }).X(0) - 1960);
    }

    [Fact]
    public void DriftAbsorbedWhenStillButNotWhenTurning()
    {
        var c = ScreenCanvas.For(new[] { 0, 1 }, 0);
        var m = new ViewportMapper(c.Width, 1920, ScreenModel.DefaultGain, 1.0, 1.0);
        var dc = new DriftCompensator(0.6, 0.5);
        m.Recenter(0, 0);
        double yaw = 0;
        for (double t = 0; t < 120; t += 0.01)                      // 头不动，传感器每秒往右漂 0.11°（≈6.6°/分）
        {
            yaw -= 0.11 * 0.01;
            double d = dc.Step(yaw, t);
            if (d != 0) m.Shift(d);
            m.Update(yaw);
        }
        Assert.InRange(yaw, -13.3, -13.1);
        Assert.Equal(0, m.Update(yaw));                              // 漂了 13° 画面还在主屏
        for (double t = 120; t < 121; t += 0.01)                    // 1 秒内右转 42°：正常转头不被吸收
        {
            yaw -= 0.42;
            double d = dc.Step(yaw, t);
            if (d != 0) m.Shift(d);
        }
        Assert.Equal(1, c.InView(m.Update(yaw)));
    }

    [Fact]
    public void ZeroGapScreensTouch()
    {
        var c = ScreenCanvas.For(new[] { -1, 0, 1 }, 0, 0);
        Assert.Equal(1920, c.X(0) - c.X(-1));                       // 两块屏连在一起，中间没有黑缝
        Assert.Equal(3 * 1920, c.Width);
    }

    [Fact]
    public void MultiScreenNoMarginStopsAtEdge()
    {
        var c = ScreenCanvas.For(new[] { 0, 1 }, 0);
        Assert.Equal(0, c.X(0));
        Assert.Equal(2 * 1960 - 40, c.Width);
        var m = new ViewportMapper(c.Width, 1920, ScreenModel.DefaultGain, 1.0, 1.0);
        m.Recenter(0, c.X(0));
        Assert.Equal(0, m.Update(30));                               // 往左转到头：停在主屏，不露黑边
        Assert.Equal((int)c.X(1), m.Update(-120));                   // 往右转过头：停在右屏
        Assert.Equal(1960, ScreenCanvas.For(new[] { 0 }, 0).X(0));    // 1 块屏照样留边（固定在空中要能看偏）
    }

    [Fact]
    public void ThreeScreensHeadTurnWithCanvas()
    {
        var c = new ScreenCanvas(new[] { -1, 0, 1 });
        var m = new ViewportMapper(c.Width, 1920, ScreenModel.DefaultGain, 1.0, 1.0);
        m.Recenter(0, c.X(0));
        Assert.Equal((int)c.X(0), m.Update(0));                      // 正视 = 主屏
        int left = m.Update(43.0);                                   // 左转约 42° 看到相邻一整块屏
        Assert.Equal(0, c.InView(left) is int p ? p + 1 : 99);
        int right = m.Update(-43.0);
        Assert.Equal(1, c.InView(right));
        Assert.Null(c.InView(m.Update(-130)));                      // 转过头 → 看向空白处
    }

    [Fact]
    public void AdjacentScreenAbout42Degrees() =>
        Assert.InRange(ScreenModel.PitchPx / ScreenModel.DefaultGain, 41.5, 43.5);
}

public class LayoutPlanTests
{
    static DisplayInfo D(string name, DisplayRole role, bool primary = false, bool attached = true, int x = 0, int y = 0, int w = 1920, int h = 1080) =>
        new(name, "", role, primary, attached, x, y, w, h, 60);

    static readonly DisplayInfo Main = D(@"\\.\DISPLAY1", DisplayRole.Main, true, w: 2560, h: 1600);
    static readonly DisplayInfo Glasses = D(@"\\.\DISPLAY3", DisplayRole.Glasses, x: 2560);
    static readonly DisplayInfo Vdd22 = D(@"\\.\DISPLAY22", DisplayRole.Vdd, attached: false);
    static readonly DisplayInfo Vdd23 = D(@"\\.\DISPLAY23", DisplayRole.Vdd, attached: false);

    [Fact]
    public void TwoScreensRight()
    {
        var p = DisplayTopology.Plan(new[] { Main, Glasses, Vdd22, Vdd23 }, new[] { 0, 1 }, out _)!;
        Assert.Equal(new Placement(0, 0, 1920, 1080), p.Items[Main.Name]);
        Assert.Equal(new Placement(1920, 0, 1920, 1080), p.Items[Vdd22.Name]);
        Assert.True(p.Items[Vdd23.Name].Detach);                       // 用不上的虚拟屏断开
        Assert.Equal(1080, p.Items[Glasses.Name].Y);                    // 眼镜屏在第二行
        Assert.Equal(Vdd22.Name, p.ScreenByPos[1]);
    }

    [Fact]
    public void TwoScreensLeft()
    {
        var p = DisplayTopology.Plan(new[] { Main, Glasses, Vdd22, Vdd23 }, new[] { -1, 0 }, out _)!;
        Assert.Equal(new Placement(-1920, 0, 1920, 1080), p.Items[p.ScreenByPos[-1]]);
        Assert.Equal(Vdd22.Name, p.ScreenByPos[-1]);
    }

    [Fact]
    public void ThreeScreens()
    {
        var p = DisplayTopology.Plan(new[] { Main, Glasses, Vdd23, Vdd22 }, new[] { -1, 0, 1 }, out _)!;
        Assert.Equal(Vdd22.Name, p.ScreenByPos[1]);                     // 小号 = 右
        Assert.Equal(Vdd23.Name, p.ScreenByPos[-1]);
        Assert.Equal(new Placement(-1920, 0, 1920, 1080), p.Items[Vdd23.Name]);
        Assert.Equal((0, 0), (p.Items[Main.Name].X, p.Items[Main.Name].Y));
    }

    [Fact]
    public void OneScreenDetachesAllVdd()
    {
        var p = DisplayTopology.Plan(new[] { Main, Glasses, Vdd22, Vdd23 }, new[] { 0 }, out _)!;
        Assert.True(p.Items[Vdd22.Name].Detach && p.Items[Vdd23.Name].Detach);
        Assert.Single(p.ScreenByPos);
    }

    [Fact]
    public void MissingPiecesGiveReadableProblems()
    {
        Assert.Null(DisplayTopology.Plan(new[] { Main, Vdd22 }, new[] { 0, 1 }, out var p1));
        Assert.Contains(p1, s => s.Contains("眼镜"));
        Assert.Null(DisplayTopology.Plan(new[] { Main, Glasses }, new[] { 0, 1 }, out var p2));
        Assert.Contains(p2, s => s.Contains("虚拟屏"));
        Assert.Null(DisplayTopology.Plan(new[] { Main, Glasses, Vdd22 }, new[] { -1, 0, 1 }, out var p3));
        Assert.Contains(p3, s => s.Contains("不够"));
        Assert.NotNull(DisplayTopology.Plan(new[] { Main, Glasses }, new[] { 0 }, out _));   // 1 块屏不需要虚拟屏
    }

    [Fact]
    public void OtherMonitorsGoToSecondRowWithoutOverlap()
    {
        var other = D(@"\\.\DISPLAY2", DisplayRole.Other, x: 4480);
        var p = DisplayTopology.Plan(new[] { Main, Glasses, Vdd22, other }, new[] { 0, 1 }, out _)!;
        Assert.Equal(1080, p.Items[other.Name].Y);
        Assert.True(p.Items[other.Name].X >= 1920);
    }

    [Fact]
    public void GlassesAsPrimaryStillUsesLaptopAsMain()
    {
        var mainNotPrimary = D(@"\\.\DISPLAY1", DisplayRole.Other, false, w: 2560, h: 1600);
        var glassesPrimary = D(@"\\.\DISPLAY3", DisplayRole.Glasses, true);
        var p = DisplayTopology.Plan(new[] { mainNotPrimary, glassesPrimary, Vdd22 }, new[] { 0, 1 }, out _)!;
        Assert.Equal(mainNotPrimary.Name, p.ScreenByPos[0]);
    }
}
