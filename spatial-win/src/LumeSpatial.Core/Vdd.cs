// 虚拟显示器（VirtualDrivers Virtual-Display-Driver 25.7.23，IddCx，MIT）控制。
//
// 驱动和计划任务由安装包装好（installer\payload\install_driver.ps1、setup_vdd_tasks.ps1；v1.0.3 起），本类只负责"用"：
//   - 设备只在 LumeSpatial 运行时启用：\LumeSpatial\VDD-On / \LumeSpatial\VDD-Off（SYSTEM 身份运行 C:\ProgramData\LumeSpatial\vdd_toggle.ps1，已登录用户可触发，无 UAC）
//     原因：设备常驻时 Windows 把虚拟屏当外接显示器记住布局，拔眼镜后笔记本可能黑屏（测试版 2026-10-12 同事电脑事故）
//   - 虚拟屏数量：C:\VirtualDisplayDriver\vdd_settings.xml 的 count + 管道 RELOAD_DRIVER（无需管理员，约 15 秒）；
//     安装时已设 count=2，平时不会触发重载（WantCount）
//   - 计划任务名、驱动、配置路径与测试版 LumeSpatial Legacy（V0.3.x）完全相同：两者共用一套，卸载时只删正式版自己装的（看记号文件）
// 待办（交接说明 6.2 第 3 条）：换成公司 EV 证书签名的驱动后，硬件 ID / 管道名 / 配置路径若变化，要同步改这里、DisplayTopology.VddIds 和 installer\payload\*.ps1。
using System.Diagnostics;
using System.IO.Pipes;
using System.Text;
using System.Text.RegularExpressions;

namespace LumeSpatial.Core;

public static class Vdd
{
    public const string TaskOn = @"\LumeSpatial\VDD-On", TaskOff = @"\LumeSpatial\VDD-Off";
    public const string SettingsXml = @"C:\VirtualDisplayDriver\vdd_settings.xml";
    const string PipeName = "MTTVirtualDisplayPipe";
    public const int WantCount = 2;            // 一直保留 2 块：加减屏只接入/断开桌面（瞬间完成），不用重载驱动

    static int Schtasks(params string[] args)
    {
        var psi = new ProcessStartInfo("schtasks") { UseShellExecute = false, CreateNoWindow = true, RedirectStandardOutput = true, RedirectStandardError = true };
        foreach (var a in args) psi.ArgumentList.Add(a);
        using var p = Process.Start(psi)!;
        p.StandardOutput.ReadToEnd();
        p.WaitForExit(10000);
        return p.ExitCode;
    }

    /// <summary>开关计划任务已装（没装的电脑：虚拟屏设备常驻，按旧方式用）</summary>
    public static bool PowerTasksAvailable() => Schtasks("/query", "/tn", TaskOn) == 0 && Schtasks("/query", "/tn", TaskOff) == 0;

    public static int Count() => DisplayTopology.Enumerate().Count(d => d.Role == DisplayRole.Vdd);

    /// <summary>驱动是否装好（设备存在，不论是否启用）</summary>
    public static bool DriverInstalled() => Count() > 0 || DriverDevicePresent();

    /// <summary>注册表里有没有已绑定驱动的虚拟屏设备（设备被禁用时也在，普通用户可读）</summary>
    public static bool DriverDevicePresent()
    {
        try
        {
            using var root = Microsoft.Win32.Registry.LocalMachine.OpenSubKey(@"SYSTEM\CurrentControlSet\Enum\ROOT\DISPLAY");
            if (root == null) return false;
            foreach (var n in root.GetSubKeyNames())
            {
                using var k = root.OpenSubKey(n);
                if (MachineRules.IsBoundVddDevice(k?.GetValue("HardwareID") as string[], k?.GetValue("Driver") as string)) return true;
            }
        }
        catch (Exception e) { Log.Write("[虚拟屏] 读设备信息失败: " + e.Message); }
        return false;
    }

    static bool RunAndWait(string task, Func<bool> done, double timeoutS)
    {
        if (Schtasks("/run", "/tn", task) != 0) return false;
        var t0 = DateTime.UtcNow;
        while ((DateTime.UtcNow - t0).TotalSeconds < timeoutS)
        {
            if (done()) return true;
            Thread.Sleep(300);
        }
        return false;
    }

    public static bool On(double timeoutS = 20) => Count() > 0 || RunAndWait(TaskOn, () => Count() > 0, timeoutS);

    public static bool Off(bool wait = true, double timeoutS = 15)
    {
        if (!wait) return Schtasks("/run", "/tn", TaskOff) == 0;
        return RunAndWait(TaskOff, () => Count() == 0, timeoutS);
    }

    public static int? ConfiguredCount()
    {
        try
        {
            var m = Regex.Match(File.ReadAllText(SettingsXml), @"<count>\s*(\d+)\s*</count>");
            return m.Success ? int.Parse(m.Groups[1].Value) : null;
        }
        catch { return null; }
    }

    /// <summary>确保有 n 块虚拟屏：改 xml + RELOAD_DRIVER，等新数量出现。已对则立即返回</summary>
    public static bool EnsureCount(int n, Action<string>? progress = null)
    {
        string xml;
        try { xml = File.ReadAllText(SettingsXml); }
        catch (Exception e) { Log.Write($"[虚拟屏] 读不到 {SettingsXml}: {e.Message}"); return Count() >= n; }
        var m = Regex.Match(xml, @"<count>\s*(\d+)\s*</count>");
        if (!m.Success) { Log.Write("[虚拟屏] 配置里没有 <count>"); return Count() >= n; }
        if (int.Parse(m.Groups[1].Value) == n && Count() == n) return true;
        Log.Write($"[虚拟屏] 数量 {m.Groups[1].Value} → {n}，重新加载驱动");
        progress?.Invoke("正在准备虚拟屏（第一次约 15 秒）…");
        try
        {
            File.WriteAllText(SettingsXml, xml[..m.Groups[1].Index] + n + xml[(m.Groups[1].Index + m.Groups[1].Length)..], new UTF8Encoding(false));
            Send("RELOAD_DRIVER");
        }
        catch (Exception e) { Log.Write("[虚拟屏] 切换数量失败: " + e.Message); return false; }
        bool ok = DisplayTopology.WaitSettle(ds => ds.Count(d => d.Role == DisplayRole.Vdd) == n, 20);
        Thread.Sleep(1000);       // 新虚拟屏刚出现时拓扑仍在变化，稍等再布局
        Log.Write($"[虚拟屏] 重载后 {Count()} 块");
        return ok;
    }

    /// <summary>向驱动控制管道发命令（UTF-16LE，与 VDD Control 一致）</summary>
    public static string Send(string cmd, int timeoutMs = 3000)
    {
        using var pipe = new NamedPipeClientStream(".", PipeName, PipeDirection.InOut);
        pipe.Connect(timeoutMs);
        var b = Encoding.Unicode.GetBytes(cmd);
        pipe.Write(b, 0, b.Length);
        pipe.Flush();
        var buf = new byte[4096];
        try
        {
            var t = pipe.ReadAsync(buf, 0, buf.Length);
            if (t.Wait(timeoutMs)) return Encoding.Unicode.GetString(buf, 0, t.Result);
        }
        catch { }
        return "";
    }
}
