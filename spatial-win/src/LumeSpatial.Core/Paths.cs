// 文件位置与日志。所有路径按"当前用户"取：
//   设置   %APPDATA%\LumeSpatial\settings.json
//   备份   %LOCALAPPDATA%\LumeSpatial\data\display_backup.json（存在 = 显示设置被 LumeSpatial 改过、还没恢复；启动/守护/--restore 都靠它判断）
//   日志   %LOCALAPPDATA%\LumeSpatial\logs\spatial_yyyyMMdd.log（一天一个，保留 14 天；面板"导出日志"打包最近 7 个到桌面）
// 注意：安装/卸载程序以管理员身份调 LumeSpatial.exe --restore 时，如果管理员是另一个账号，读到的是那个账号的备份（见交接说明 已知问题）。
namespace LumeSpatial.Core;

public static class Paths
{
    /// <summary>测试专用：不为空时所有文件都放到这个目录下，绝不碰真实用户数据</summary>
    public static string? RootOverride { get; set; }

    /// <summary>设置（漫游）：%APPDATA%\LumeSpatial</summary>
    public static string Config => RootOverride != null ? Path.Combine(RootOverride, "config") : Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData), "LumeSpatial");
    /// <summary>运行数据（本机）：%LOCALAPPDATA%\LumeSpatial\data</summary>
    public static string Data => RootOverride != null ? Path.Combine(RootOverride, "data") : Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "LumeSpatial", "data");
    public static string Logs => RootOverride != null ? Path.Combine(RootOverride, "logs") : Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "LumeSpatial", "logs");

    public static string Settings => Path.Combine(Config, "settings.json");
    public static string DisplayBackup => Path.Combine(Data, "display_backup.json");
    public static string DisplayBackupRestored => Path.Combine(Data, "display_backup_restored.json");
}

/// <summary>线程安全的追加式日志。每行格式 "HH:mm:ss.fff [模块] 内容"；模块标签：[主控] [渲染] [捕获] [转头] [显示] [虚拟屏] [窗口] [界面] [守护] 等，
/// 查问题时按标签过滤。写失败静默忽略（日志不能影响主流程）。</summary>
public static class Log
{
    static readonly object Lock = new();
    public static event Action<string>? Line;            // 预留：界面实时显示日志用，目前没有订阅者

    public static string CurrentFile => Path.Combine(Paths.Logs, $"spatial_{DateTime.Now:yyyyMMdd}.log");

    public static void Write(string s)
    {
        string line = $"{DateTime.Now:HH:mm:ss.fff} {s}";
        lock (Lock)
        {
            try
            {
                Directory.CreateDirectory(Paths.Logs);
                File.AppendAllText(CurrentFile, line + Environment.NewLine);
            }
            catch { }
        }
        System.Diagnostics.Debug.WriteLine(line);
        Line?.Invoke(line);
    }

    /// <summary>删掉 14 天前的日志</summary>
    public static void Prune()
    {
        try
        {
            foreach (var f in Directory.EnumerateFiles(Paths.Logs, "spatial_*.log"))
                if (File.GetLastWriteTime(f) < DateTime.Now.AddDays(-14)) File.Delete(f);
        }
        catch { }
    }
}
