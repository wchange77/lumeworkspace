// 推荐屏数、开机自启、导出日志、检查更新、崩溃守护
using System.Diagnostics;
using System.IO.Compression;
using System.Net.Http;
using System.Text.Json;
using LumeSpatial.Core;
using Microsoft.Win32;
using Vortice.DXGI;

namespace LumeSpatial.App;

public static class SystemInfo
{
    /// <summary>按显卡推荐屏数（产品定义 3.2）：核显轻薄本 2 块，独显电脑 3 块</summary>
    public static (int count, string kind) RecommendedScreens()
    {
        try
        {
            using var f = DXGI.CreateDXGIFactory1<IDXGIFactory1>();
            for (uint i = 0; f.EnumAdapters1(i, out var ad).Success; i++)
            {
                var d = ad!.Description1;
                ad.Dispose();
                if ((d.Flags & AdapterFlags.Software) != 0) continue;
                if (MachineRules.IsDiscreteGpu(d.Description, d.VendorId, (long)(ulong)d.DedicatedVideoMemory))
                {
                    Log.Write($"[电脑] 独立显卡：{d.Description}（显存 {(ulong)d.DedicatedVideoMemory >> 20} MB）");
                    return (3, "独显电脑");
                }
            }
        }
        catch (Exception e) { Log.Write("[电脑] 显卡识别失败: " + e.Message); }
        return (2, "核显轻薄本");
    }

    const string RunKey = @"Software\Microsoft\Windows\CurrentVersion\Run";

    /// <summary>开机自启：写当前用户的 HKCU Run（不需要管理员）。--autostart 参数目前程序里不区分，和双击打开一样</summary>
    public static void SetAutoStart(bool on)
    {
        try
        {
            using var k = Registry.CurrentUser.OpenSubKey(RunKey, true)!;
            if (on) k.SetValue("LumeSpatial", $"\"{Environment.ProcessPath}\" --autostart");
            else k.DeleteValue("LumeSpatial", false);
        }
        catch (Exception e) { Log.Write("[电脑] 开机自启设置失败: " + e.Message); }
    }

    /// <summary>运行记录打包到桌面：日志 + 设置 + 当前显示器状态</summary>
    public static string? ExportLogs(string version)
    {
        try
        {
            var path = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory), $"LumeSpatial日志_{DateTime.Now:yyyy-MM-dd_HHmm}.zip");
            using var zip = ZipFile.Open(path, ZipArchiveMode.Create);
            foreach (var f in Directory.EnumerateFiles(Paths.Logs, "*.log").OrderByDescending(File.GetLastWriteTime).Take(7))
            {
                using var src = new FileStream(f, FileMode.Open, FileAccess.Read, FileShare.ReadWrite);
                using var dst = zip.CreateEntry(Path.GetFileName(f)).Open();
                src.CopyTo(dst);
            }
            if (File.Exists(Paths.Settings)) zip.CreateEntryFromFile(Paths.Settings, "settings.json");
            using (var w = new StreamWriter(zip.CreateEntry("system.txt").Open()))
            {
                w.WriteLine($"LumeSpatial {version} · {Environment.OSVersion} · {RecommendedScreens().kind}");
                w.WriteLine(DisplayTopology.Describe(DisplayTopology.Enumerate()));
                w.WriteLine($"虚拟屏驱动：{(Vdd.DriverInstalled() ? "已装" : "未装")} · 开关任务：{(Vdd.PowerTasksAvailable() ? "有" : "无")} · 配置数量 {Vdd.ConfiguredCount()}");
                w.WriteLine($"转头传感器：{(ImuReader.FindDevice()?.DevicePath ?? "没找到")}");
            }
            // 每份日志都带电脑检查结果，查问题时不用再来回问配置。LumeSpatial 正在运行，不试抓屏
            using (var w = new StreamWriter(zip.CreateEntry("doctor.txt").Open()))
            {
                var facts = DoctorRunner.Collect(version, probeCapture: false);
                w.Write(DoctorRunner.Render(facts, Doctor.Evaluate(facts)));
            }
            Log.Write("[日志] 已导出 " + path);
            return path;
        }
        catch (Exception e) { Log.Write("[日志] 导出失败: " + e.Message); return null; }
    }

    // ---------------- 自动更新（v1.0.6 修 KI-03） ----------------
    // 服务器上放一个版本 JSON（地址填设置 updateUrl；官网定了以后把默认值写进 Settings.UpdateUrl）：
    //   {"version":"1.1.0","notes":"一句话","url":"下载页","installer":"安装包直链 .exe","sha256":"安装包 SHA-256（十六进制）"}
    // installer + sha256 都有 → "立即更新"一键：后台下载 → 校验 SHA-256 → 退出 LumeSpatial（恢复显示）→ 静默运行安装包（弹一次 UAC）→ 装完自动重开
    // 缺任一项 → 退回打开下载页。签名证书到位后，建议再加一道 Authenticode 签名校验（WinVerifyTrust）。
    // 自动检查：Controller 在启动 1 分钟后查一次，之后每 24 小时一次（只在 updateUrl 非空时）。

    /// <summary>服务器上的新版本信息</summary>
    public sealed record UpdateInfo(string Version, string Notes, string? Page, string? Installer, string? Sha256)
    {
        public bool OneClick => UpdateUrls.IsAllowed(Installer) && !string.IsNullOrWhiteSpace(Sha256);
    }

    /// <summary>检查更新。地址为空（官网还没定）时直接说已是最新。返回给用户看的一句话 + 新版本信息（没有新版本为 null）</summary>
    public static async Task<(string message, UpdateInfo? info)> CheckUpdate(string url, string current)
    {
        if (string.IsNullOrWhiteSpace(url)) return ($"已是最新版本 {current}", null);
        if (!UpdateUrls.IsAllowed(url))
        {
            Log.Write("[更新] 地址不是 HTTPS，不检查: " + url);
            return ("检查更新失败，请稍后再试", null);
        }
        try
        {
            using var http = new HttpClient { Timeout = TimeSpan.FromSeconds(8) };
            using var doc = JsonDocument.Parse(await http.GetStringAsync(url));
            var root = doc.RootElement;
            string? S(string k) => root.TryGetProperty(k, out var e) && e.ValueKind == JsonValueKind.String ? e.GetString() : null;
            var v = S("version") ?? current;
            if (Version.Parse(v) <= Version.Parse(current)) return ($"已是最新版本 {current}", null);
            Log.Write($"[更新] 发现新版本 {v}");
            return ($"发现新版本 {v}", new UpdateInfo(v, S("notes") ?? "", S("url"), S("installer"), S("sha256")));
        }
        catch (Exception e)
        {
            Log.Write("[更新] 检查失败: " + e.Message);
            return ("检查更新失败，请稍后再试", null);
        }
    }

    public static void OpenPage(string? page)
    {
        if (string.IsNullOrWhiteSpace(page)) return;
        // 地址来自服务器 JSON，交给系统外壳打开前必须确认是网页地址（否则可以是任意程序或文件路径）
        if (!UpdateUrls.IsAllowed(page)) { Log.Write("[更新] 下载页地址不是 HTTPS，不打开: " + page); return; }
        try { Process.Start(new ProcessStartInfo(page) { UseShellExecute = true }); }
        catch (Exception e) { Log.Write("[更新] 打开下载页失败: " + e.Message); }
    }

    /// <summary>下载安装包到 %TEMP% 并校验 SHA-256。成功返回本地路径，失败返回 null（原因写日志）</summary>
    public static async Task<string?> DownloadUpdate(UpdateInfo u)
    {
        var path = Path.Combine(Path.GetTempPath(), $"LumeSpatial_update_v{u.Version}.exe");
        try
        {
            using var http = new HttpClient { Timeout = TimeSpan.FromMinutes(10) };
            await using (var src = await http.GetStreamAsync(u.Installer))
            await using (var dst = File.Create(path))
                await src.CopyToAsync(dst);
            string got;
            await using (var f = File.OpenRead(path))
                got = Convert.ToHexString(await System.Security.Cryptography.SHA256.HashDataAsync(f));
            if (!got.Equals(u.Sha256!.Trim(), StringComparison.OrdinalIgnoreCase))
            {
                Log.Write($"[更新] 安装包校验不通过：期望 {u.Sha256}，实际 {got}");
                File.Delete(path);
                return null;
            }
            Log.Write($"[更新] 已下载并校验 {path}");
            return path;
        }
        catch (Exception e)
        {
            Log.Write("[更新] 下载失败: " + e.Message);
            try { File.Delete(path); } catch { }
            return null;
        }
    }

    /// <summary>静默运行安装包（Inno：/SILENT 只显示进度不提问；装完由安装包 [Run] 里 Check: WizardSilent 那一项重开 LumeSpatial）</summary>
    public static bool RunInstaller(string path)
    {
        try
        {
            Process.Start(new ProcessStartInfo(path, "/SILENT /SUPPRESSMSGBOXES /NORESTART") { UseShellExecute = true });
            Log.Write("[更新] 已启动安装包");
            return true;
        }
        catch (Exception e) { Log.Write("[更新] 启动安装包失败: " + e.Message); return false; }
    }

    public enum DriverResult { Ok, NeedsRestart, Denied, Failed, NoScript }

    /// <summary>引导第 3 步"安装"（v1.0.6 修 KI-05）：提权运行安装目录里的 setup\install_driver.ps1，系统弹一次 UAC。
    /// 用户在 UAC 点"否" → Denied；脚本退出码非 0 → Failed（原因在 C:\ProgramData\LumeSpatial-Setup.log）；开发版没有 setup 目录 → NoScript。
    /// 会阻塞 10–30 秒，调用方放到后台线程</summary>
    public static DriverResult InstallDriver()
    {
        var script = Path.Combine(AppContext.BaseDirectory, "setup", "install_driver.ps1");
        if (!File.Exists(script)) return DriverResult.NoScript;
        try
        {
            using var p = Process.Start(new ProcessStartInfo("powershell.exe", $"-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File \"{script}\"")
                { UseShellExecute = true, Verb = "runas", WindowStyle = ProcessWindowStyle.Hidden })!;
            if (!p.WaitForExit(180_000)) { Log.Write("[驱动] 安装超时"); return DriverResult.Failed; }
            Log.Write($"[驱动] 安装脚本退出码 {p.ExitCode}");
            if (p.ExitCode == 3010) return DriverResult.NeedsRestart;   // 驱动装好了，但要重启电脑才生效
            return p.ExitCode == 0 && Vdd.DriverInstalled() ? DriverResult.Ok : DriverResult.Failed;
        }
        catch (System.ComponentModel.Win32Exception e) when (e.NativeErrorCode == 1223)   // ERROR_CANCELLED：UAC 点了"否"
        {
            Log.Write("[驱动] 用户拒绝了管理员权限");
            return DriverResult.Denied;
        }
        catch (Exception e) { Log.Write("[驱动] 安装失败: " + e.Message); return DriverResult.Failed; }
    }

    /// <summary>崩溃守护（交接说明 6.2 第 7 条：程序崩溃也要把分辨率和显示布局恢复）：
    /// 主程序启动时带 --guard 起一个自己的副本，它等主程序结束；结束时显示备份还在（= 没来得及恢复）就替它恢复、关虚拟屏。</summary>
    public static void StartGuard()
    {
        try
        {
            Process.Start(new ProcessStartInfo(Environment.ProcessPath!, $"--guard {Environment.ProcessId}") { UseShellExecute = false, CreateNoWindow = true });
        }
        catch (Exception e) { Log.Write("[守护] 启动失败: " + e.Message); }
    }

    public static void RunGuard(int pid)
    {
        try
        {
            int? code = ProcessWatch.WaitForExit(pid);         // 主程序已经不在时也继续往下：备份还在就要恢复
            if (!DisplayTopology.HasBackup) return;
            Log.Write($"[守护] LumeSpatial 意外结束（退出码 {code?.ToString() ?? "未知"}），恢复显示设置");
            unsafe { Native.ClipCursor(null); }
            DisplayTopology.Restore();
            if (Vdd.PowerTasksAvailable()) Vdd.Off();
            Thread.Sleep(1000);
            DisplayTopology.VerifyRestored();
            DisplayTopology.EnsurePcScreen();
            Log.Write("[守护] 恢复完成");
        }
        catch (Exception e) { Log.Write("[守护] 恢复失败: " + e); }
    }
}
