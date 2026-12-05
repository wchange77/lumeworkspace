// LumeSpatial.exe --doctor：收集这台电脑的信息，按 LumeSpatial.Core.Doctor 的规则给结论，写成 txt（给人看）+ json（汇总矩阵用）。
// 只读：不改显示设置，不开虚拟屏。抓屏试验只建一次 DXGI 复制就关掉，不保存任何画面。
using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.Json;
using LumeSpatial.Core;
using Microsoft.Win32;
using Vortice.Direct3D11;
using Vortice.DXGI;

namespace LumeSpatial.App;

public static class DoctorRunner
{
    [DllImport("user32")] static extern int GetSystemMetrics(int index);
    const int SM_REMOTESESSION = 0x1000;

    /// <param name="probeCapture">要不要试抓屏。LumeSpatial 正在运行时不要试（抓屏会话数量有限）</param>
    public static DoctorFacts Collect(string version, bool probeCapture = true)
    {
        var gpus = new List<DoctorGpu>();
        var outputs = new Dictionary<string, (string adapter, string? capture, bool hdr)>();
        try
        {
            using var f = DXGI.CreateDXGIFactory1<IDXGIFactory1>();
            for (uint i = 0; f.EnumAdapters1(i, out var ad).Success; i++)
            {
                using (ad)
                {
                    var d = ad!.Description1;
                    if ((d.Flags & AdapterFlags.Software) != 0) continue;
                    long bytes = (long)(ulong)d.DedicatedVideoMemory;
                    gpus.Add(new(d.Description, d.VendorId, bytes >> 20, MachineRules.IsDiscreteGpu(d.Description, d.VendorId, bytes)));
                    for (uint j = 0; ad.EnumOutputs(j, out var o).Success; j++)
                        using (o)
                            outputs[o!.Description.DeviceName] = (d.Description, probeCapture ? ProbeCapture(ad, o) : null, IsHdr(o));
                }
            }
        }
        catch (Exception e) { Log.Write("[检查] 读显卡失败: " + e.Message); }

        var monitors = new List<DoctorMonitor>();
        foreach (var d in DisplayTopology.Enumerate())
        {
            var modes = Safe(() => DisplayTopology.Modes(d.Name), new());
            outputs.TryGetValue(d.Name, out var o);
            monitors.Add(new(d.Name, d.HwId, d.Role.ToString(), d.Attached, d.Primary, d.W, d.H, d.Hz, d.Attached ? Safe(() => DisplayTopology.GetScale(d.Name), null) : null,
                Safe(() => DisplayTopology.MonitorName(d.Name), null),
                modes.Any(m => m.w == 1920 && m.h == 1080), modes.Any(m => m is { w: 1920, h: 1080, hz: 60 }), o.adapter, o.capture, o.hdr));
        }

        return new DoctorFacts
        {
            SpatialVersion = version,
            OsBuild = Environment.OSVersion.Version.Build,
            OsText = Environment.OSVersion.ToString(),
            SmartAppControl = Registry.GetValue(@"HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Control\CI\Policy", "VerifiedAndReputablePolicyState", null) as int?,
            RemoteSession = GetSystemMetrics(SM_REMOTESESSION) != 0,
            PowerShellPolicy = Registry.GetValue(@"HKEY_LOCAL_MACHINE\SOFTWARE\Policies\Microsoft\Windows\PowerShell", "ExecutionPolicy", null) as string,
            Gpus = gpus.Distinct().ToList(),      // 虚拟显示器会让同一块显卡被枚举多次
            Monitors = monitors,
            OtherVirtualDisplays = OtherVirtualDisplays(),
            Antivirus = Antivirus(),
            VddBound = Vdd.DriverDevicePresent(),
            TasksOk = Safe(Vdd.PowerTasksAvailable, false),
            ImuFound = Safe(() => ImuReader.FindDevice() != null, false),
            BackupAgeDays = File.Exists(Paths.DisplayBackup) ? (DateTime.Now - File.GetLastWriteTime(Paths.DisplayBackup)).TotalDays : null,
            RecommendedScreens = SystemInfo.RecommendedScreens().count,
        };
    }

    static T Safe<T>(Func<T> f, T fallback)
    {
        try { return f(); }
        catch (Exception e) { Log.Write("[检查] " + e.Message); return fallback; }
    }

    /// <summary>真的建一次桌面复制再关掉：各种显卡和驱动组合能不能抓屏，只有试了才知道</summary>
    static string ProbeCapture(IDXGIAdapter1 ad, IDXGIOutput o)
    {
        try
        {
            D3D11.D3D11CreateDevice(ad, Vortice.Direct3D.DriverType.Unknown, DeviceCreationFlags.BgraSupport, new[] { Vortice.Direct3D.FeatureLevel.Level_11_0 },
                                    out ID3D11Device dev, out ID3D11DeviceContext ctx).CheckError();
            using (dev)
            using (ctx)
            using (var o1 = o.QueryInterface<IDXGIOutput1>())
            using (o1.DuplicateOutput(dev))
                return "OK";
        }
        catch (Exception e) { return $"0x{e.HResult:X8} {e.Message}"; }
    }

    static bool IsHdr(IDXGIOutput o)
    {
        try
        {
            using var o6 = o.QueryInterfaceOrNull<IDXGIOutput6>();
            return o6 != null && o6.Description1.ColorSpace == ColorSpaceType.RgbFullG2084NoneP2020;
        }
        catch { return false; }
    }

    /// <summary>别的软件装的虚拟显示器（硬件 ID 在 ROOT\DISPLAY 下）：向日葵、Parsec、Virtual Desktop 等</summary>
    static List<string> OtherVirtualDisplays()
    {
        var res = new List<string>();
        try
        {
            using var root = Registry.LocalMachine.OpenSubKey(@"SYSTEM\CurrentControlSet\Enum\ROOT\DISPLAY");
            if (root == null) return res;
            foreach (var n in root.GetSubKeyNames())
            {
                using var k = root.OpenSubKey(n);
                var id = (k?.GetValue("HardwareID") as string[])?.FirstOrDefault();
                if (id != null && !id.Equals(@"Root\MttVDD", StringComparison.OrdinalIgnoreCase)) res.Add(id);
            }
        }
        catch (Exception e) { Log.Write("[检查] 读虚拟显示器失败: " + e.Message); }
        return res;
    }

    static List<string> Antivirus()
    {
        try
        {
            var psi = new ProcessStartInfo("powershell.exe", "-NoProfile -NonInteractive -Command \"[Console]::OutputEncoding=[Text.Encoding]::UTF8; Get-CimInstance -Namespace root/SecurityCenter2 -ClassName AntivirusProduct | ForEach-Object displayName\"")
                { UseShellExecute = false, CreateNoWindow = true, RedirectStandardOutput = true, StandardOutputEncoding = Encoding.UTF8 };
            using var p = Process.Start(psi)!;
            var read = p.StandardOutput.ReadToEndAsync();
            if (!p.WaitForExit(8000)) { p.Kill(); return new(); }
            return read.Result.Split('\n', StringSplitOptions.TrimEntries | StringSplitOptions.RemoveEmptyEntries).Distinct().ToList();
        }
        catch { return new(); }
    }

    public static string Render(DoctorFacts f, List<DoctorFinding> findings)
    {
        var s = new StringBuilder();
        s.AppendLine($"LumeSpatial 电脑检查 · {DateTime.Now:yyyy-MM-dd HH:mm} · LumeSpatial {f.SpatialVersion}");
        s.AppendLine($"结论：{Doctor.Verdict(findings)}");
        s.AppendLine();
        foreach (var x in findings.OrderByDescending(x => x.Level))
        {
            s.AppendLine($"[{x.Level switch { DoctorLevel.Fail => "问题", DoctorLevel.Warn => "注意", _ => "说明" }}] {x.Message}");
            if (x.Action != "") s.AppendLine($"       怎么办：{x.Action}");
        }
        s.AppendLine();
        s.AppendLine($"系统：{f.OsText}（智能应用控制 {f.SmartAppControl?.ToString() ?? "无"}）");
        s.AppendLine($"推荐屏数：{f.RecommendedScreens}");
        foreach (var g in f.Gpus) s.AppendLine($"显卡：{g.Name} 专用显存 {g.DedicatedMB} MB {(g.Discrete ? "独显" : "核显")}");
        foreach (var m in f.Monitors)
            s.AppendLine($"屏幕：{m.Name} {m.Role} {m.HwId} {m.EdidName} {(m.Attached ? $"{m.W}×{m.H}@{m.Hz} {m.Scale}%" : "未接入")} {(m.Primary ? "主显示器" : "")} 1080p={(m.Has1080 ? (m.Has1080At60 ? "有60Hz" : "无60Hz") : "无")} 显卡={m.Adapter} 抓屏={m.Capture ?? "未试"} HDR={m.Hdr}");
        s.AppendLine($"驱动：{(f.VddBound ? "已装" : "未装")} · 开关任务：{(f.TasksOk ? "有" : "无")} · 转头传感器：{(f.ImuFound ? "找到" : "没找到")}");
        if (f.Antivirus.Count > 0) s.AppendLine("杀毒软件：" + string.Join("、", f.Antivirus));
        return s.ToString();
    }

    /// <summary>写报告到 dir，返回 txt 路径</summary>
    public static string WriteReport(string dir, string version)
    {
        var f = Collect(version);
        var findings = Doctor.Evaluate(f);
        Directory.CreateDirectory(dir);
        var stamp = $"{Environment.MachineName}_{DateTime.Now:yyyyMMdd_HHmm}";
        var txt = Path.Combine(dir, $"LumeSpatial电脑检查_{stamp}.txt");
        File.WriteAllText(txt, Render(f, findings), new UTF8Encoding(true));
        File.WriteAllText(Path.ChangeExtension(txt, ".json"), JsonSerializer.Serialize(new { facts = f, findings, verdict = Doctor.Verdict(findings) },
            new JsonSerializerOptions { WriteIndented = true, Encoder = System.Text.Encodings.Web.JavaScriptEncoder.UnsafeRelaxedJsonEscaping, Converters = { new System.Text.Json.Serialization.JsonStringEnumConverter() } }), new UTF8Encoding(false));
        return txt;
    }
}
