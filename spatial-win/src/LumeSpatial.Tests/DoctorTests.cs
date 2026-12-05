using LumeSpatial.Core;
using Xunit;

namespace LumeSpatial.Tests;

public class DoctorTests
{
    static DoctorMonitor Main(int w = 1920, int h = 1080, bool has1080 = true, bool has60 = true, string? cap = "OK", bool hdr = false, string? adapter = "AMD") =>
        new("D1", "LEN8292", "Main", true, true, w, h, 60, 100, null, has1080, has60, adapter, cap, hdr);
    static DoctorMonitor Glasses(int w = 1920, string? cap = "OK") =>
        new("D2", "GLS0001", "Glasses", true, false, w, 1080, 60, 100, null, true, true, "AMD", cap, false);
    static DoctorFacts Healthy() => new()
    {
        OsBuild = 26200, VddBound = true, TasksOk = true, ImuFound = true, RecommendedScreens = 2,
        Gpus = new() { new("AMD Radeon(TM) Graphics", 0x1002, 512, false) },
        Monitors = new() { Main(), Glasses() },
    };
    static bool Has(DoctorFacts f, string code, DoctorLevel level) => Doctor.Evaluate(f).Any(x => x.Code == code && x.Level == level);

    [Fact]
    public void HealthyMachinePassesWithNoFindings()
    {
        var r = Doctor.Evaluate(Healthy());
        Assert.Empty(r);
        Assert.Equal("通过", Doctor.Verdict(r));
    }

    [Fact] public void OldWindowsFails() => Assert.True(Has(Healthy() with { OsBuild = 18363 }, "OS_TOO_OLD", DoctorLevel.Fail));
    [Fact] public void SmartAppControlOnFails() => Assert.True(Has(Healthy() with { SmartAppControl = 1 }, "SMART_APP_CONTROL", DoctorLevel.Fail));
    [Fact] public void SmartAppControlOffIsSilent() => Assert.Empty(Doctor.Evaluate(Healthy() with { SmartAppControl = 0 }));
    [Fact] public void RemoteDesktopFails() => Assert.True(Has(Healthy() with { RemoteSession = true }, "REMOTE_SESSION", DoctorLevel.Fail));
    [Fact] public void ManagedPowerShellFails() => Assert.True(Has(Healthy() with { PowerShellPolicy = "AllSigned" }, "PS_POLICY", DoctorLevel.Fail));
    [Fact] public void MissingDriverFails() => Assert.True(Has(Healthy() with { VddBound = false }, "DRIVER_MISSING", DoctorLevel.Fail));
    [Fact] public void MissingTasksFails() => Assert.True(Has(Healthy() with { TasksOk = false }, "TASKS_MISSING", DoctorLevel.Fail));
    [Fact] public void PortraitWarns() => Assert.True(Has(Healthy() with { Monitors = new() { Main(1080, 1920), Glasses() } }, "MAIN_PORTRAIT", DoctorLevel.Warn));
    [Fact] public void No1080Warns() => Assert.True(Has(Healthy() with { Monitors = new() { Main(2880, 1800, has1080: false), Glasses() } }, "MAIN_NO_1080", DoctorLevel.Warn));
    [Fact] public void No60HzIsOnlyInfo() => Assert.True(Has(Healthy() with { Monitors = new() { Main(has60: false), Glasses() } }, "MAIN_NO_60HZ", DoctorLevel.Info));
    [Fact] public void MainCaptureFailureFails() => Assert.True(Has(Healthy() with { Monitors = new() { Main(cap: "0x887A0004"), Glasses() } }, "CAPTURE_FAILED", DoctorLevel.Fail));
    [Fact] public void HdrWarns() => Assert.True(Has(Healthy() with { Monitors = new() { Main(hdr: true), Glasses() } }, "HDR_ON", DoctorLevel.Warn));
    [Fact] public void ScreensOnTwoGpusWarn() => Assert.True(Has(Healthy() with { Monitors = new() { Main(adapter: "Intel"), Glasses() } }, "MULTI_GPU_OUTPUTS", DoctorLevel.Warn));
    [Fact] public void OtherVirtualDisplayWarns() => Assert.True(Has(Healthy() with { OtherVirtualDisplays = new() { @"Root\OrayIddDriver" } }, "OTHER_VIRTUAL_DISPLAY", DoctorLevel.Warn));
    [Fact] public void GlassesWithoutSensorFails() => Assert.True(Has(Healthy() with { ImuFound = false }, "IMU_MISSING", DoctorLevel.Fail));
    [Fact] public void WrongGlassesResolutionWarns() => Assert.True(Has(Healthy() with { Monitors = new() { Main(), Glasses(3840) } }, "GLASSES_RES", DoctorLevel.Warn));
    [Fact] public void OldBackupWarns() => Assert.True(Has(Healthy() with { BackupAgeDays = 9 }, "STALE_BACKUP", DoctorLevel.Warn));
    [Fact] public void DefenderIsNotReported() => Assert.Empty(Doctor.Evaluate(Healthy() with { Antivirus = new() { "Windows Defender" } }));
    [Fact] public void OtherAntivirusIsNoted() => Assert.True(Has(Healthy() with { Antivirus = new() { "360安全卫士" } }, "ANTIVIRUS", DoctorLevel.Info));

    [Fact]
    public void GlassesNotPluggedInIsNotAnError()
    {
        var f = Healthy() with { ImuFound = false, Monitors = new() { Main() } };
        Assert.True(Has(f, "GLASSES_ABSENT", DoctorLevel.Info));
        Assert.DoesNotContain(Doctor.Evaluate(f), x => x.Code == "IMU_MISSING");
    }

    [Fact]
    public void VerdictReflectsWorstFinding()
    {
        Assert.StartsWith("不通过", Doctor.Verdict(Doctor.Evaluate(Healthy() with { VddBound = false, OtherVirtualDisplays = new() { "x" } })));
        Assert.StartsWith("基本通过", Doctor.Verdict(Doctor.Evaluate(Healthy() with { OtherVirtualDisplays = new() { "x" } })));
    }
}
