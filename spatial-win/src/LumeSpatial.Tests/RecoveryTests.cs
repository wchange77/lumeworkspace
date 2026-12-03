// v1.0.7：退出和崩溃恢复的回归测试。这三类 bug 都是从实机日志里发现的，单元测试原来没覆盖。
using System.Diagnostics;
using LumeSpatial.Core;
using Xunit;

namespace LumeSpatial.Tests;

public class SerialQueueTests
{
    [Fact]
    public void CommandsQueuedBehindCloseNeverRun()
    {
        var q = new SerialQueue("test", a => a());
        using var gate = new ManualResetEventSlim();
        using var done = new ManualResetEventSlim();
        var ran = new List<string>();
        q.Post(() => { gate.Wait(); ran.Add("before"); });     // 模拟主控线程正忙（开扩展屏要几秒）
        q.Close(() => { ran.Add("final"); done.Set(); });
        q.Post(() => ran.Add("poll-after-close"));             // 模拟排在后面的巡检：执行了就会把扩展屏重新打开
        Assert.True(q.Closing);
        gate.Set();
        Assert.True(done.Wait(5000));
        Thread.Sleep(50);
        Assert.Equal(new[] { "before", "final" }, ran);
    }

    [Fact]
    public void CloseOnlyRunsFinalOnce()
    {
        var q = new SerialQueue("test", a => a());
        int n = 0;
        using var done = new ManualResetEventSlim();
        q.Close(() => { n++; done.Set(); });
        q.Close(() => n++);
        Assert.True(done.Wait(5000));
        Thread.Sleep(50);
        Assert.Equal(1, n);
    }

    [Fact]
    public void WorkerStopsEvenIfFinalThrows()
    {
        var q = new SerialQueue("test", a => { try { a(); } catch { } });
        q.Close(() => throw new InvalidOperationException());
        q.Post(() => Assert.Fail("不应该执行"));
        Assert.True(q.Closing);
    }
}

public class ProcessWatchTests
{
    [Fact]
    public void ReturnsExitCodeOfProcessItDidNotStart()
    {
        // 守护进程的真实情况：进程不是它启动的，只知道 pid。Process.ExitCode 原来在这里必抛异常
        int pid;
        using (var child = Process.Start(new ProcessStartInfo("cmd.exe", "/c ping -n 2 127.0.0.1 >nul & exit 7") { UseShellExecute = false, CreateNoWindow = true })!)
            pid = child.Id;
        Assert.Equal(7, ProcessWatch.WaitForExit(pid));
    }

    [Fact]
    public void ReturnsNullWhenProcessIsGone()
    {
        int pid;
        using (var child = Process.Start(new ProcessStartInfo("cmd.exe", "/c exit 0") { UseShellExecute = false, CreateNoWindow = true })!)
        {
            pid = child.Id;
            child.WaitForExit();
        }
        Assert.Null(ProcessWatch.WaitForExit(pid));
    }
}

public class RestoreTargetsTests
{
    static DisplayInfo D(string name, string hw, DisplayRole role = DisplayRole.Main) =>
        new(name, hw, role, false, true, 0, 0, 1920, 1080, 60) { Scale = 150 };

    [Fact]
    public void SameMonitorIsRestored()
    {
        var r = DisplayTopology.RestoreTargets(new[] { D("D1", "LEN8292") }, new[] { D("D1", "LEN8292") });
        Assert.Equal("D1", Assert.Single(r).Name);
    }

    [Fact]
    public void DifferentMonitorOnSameNameIsSkipped()
    {
        // 实机：备份里 DISPLAY2 是眼镜 GLS0001，现在 DISPLAY2 是外接显示器 HWV6E4E
        var r = DisplayTopology.RestoreTargets(new[] { D("D2", "GLS0001", DisplayRole.Glasses) }, new[] { D("D2", "HWV6E4E") });
        Assert.Empty(r);
    }

    [Fact]
    public void RenamedMonitorFollowsHardwareId()
    {
        var r = DisplayTopology.RestoreTargets(new[] { D("D1", "LEN8292") }, new[] { D("D5", "LEN8292") });
        var t = Assert.Single(r);
        Assert.Equal("D5", t.Name);
        Assert.Equal(150, t.Scale);
    }

    [Fact]
    public void AmbiguousHardwareIdIsSkipped()
    {
        // 两台同型号显示器，名称又都对不上：宁可不动
        var r = DisplayTopology.RestoreTargets(new[] { D("D1", "DEL1000") }, new[] { D("D2", "DEL1000"), D("D3", "DEL1000") });
        Assert.Empty(r);
    }

    [Fact]
    public void IdenticalMonitorsKeepTheirOwnNames()
    {
        var r = DisplayTopology.RestoreTargets(new[] { D("D1", "DEL1000"), D("D2", "DEL1000") }, new[] { D("D1", "DEL1000"), D("D2", "DEL1000") });
        Assert.Equal(new[] { "D1", "D2" }, r.Select(x => x.Name));
    }

    [Fact]
    public void VirtualScreensAreNotRestored()
    {
        var r = DisplayTopology.RestoreTargets(new[] { D("D9", "MTT1337", DisplayRole.Vdd) }, new[] { D("D9", "MTT1337", DisplayRole.Vdd) });
        Assert.Empty(r);
    }
}

public class UpdateUrlTests
{
    [Theory]
    [InlineData("https://updates.example.com/setup.exe", true)]
    [InlineData("http://127.0.0.1:8123/version.json", true)]    // 本机测试
    [InlineData("http://localhost/version.json", true)]
    [InlineData("http://updates.example.com/setup.exe", false)]    // 明文：可被中间人换包，SHA-256 也能一起换
    [InlineData("file:///C:/Windows/System32/calc.exe", false)]
    [InlineData(@"C:\Windows\System32\calc.exe", false)]
    [InlineData("calc.exe", false)]
    [InlineData("", false)]
    [InlineData(null, false)]
    public void OnlyHttpsOrLoopback(string? url, bool ok) => Assert.Equal(ok, UpdateUrls.IsAllowed(url));
}
