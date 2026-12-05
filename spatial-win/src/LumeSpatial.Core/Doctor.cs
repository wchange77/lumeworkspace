// 电脑检查（LumeSpatial.exe --doctor）的判断规则。只读，不改任何设置。
// 用途：① 任何一台电脑几秒钟得到一份体检报告，出问题先看它 ② 报告是结构化的，可以汇总成兼容性矩阵，
// ③ 每条规则都有单元测试。发现新的问题电脑后，把特征加成一条规则。
namespace LumeSpatial.Core;

public sealed record DoctorMonitor(string Name, string HwId, string Role, bool Attached, bool Primary, int W, int H, int Hz, int? Scale,
                                   string? EdidName, bool Has1080, bool Has1080At60, string? Adapter, string? Capture, bool Hdr);
public sealed record DoctorGpu(string Name, uint VendorId, long DedicatedMB, bool Discrete);

public sealed record DoctorFacts
{
    public string SpatialVersion { get; init; } = "";
    public int OsBuild { get; init; }
    public string OsText { get; init; } = "";
    public int? SmartAppControl { get; init; }            // 0 关闭 1 开启 2 评估中；null 读不到（Win10 没有）
    public bool RemoteSession { get; init; }
    public string? PowerShellPolicy { get; init; }        // 组策略强制的执行策略（没有为 null）
    public List<DoctorGpu> Gpus { get; init; } = new();
    public List<DoctorMonitor> Monitors { get; init; } = new();
    public List<string> OtherVirtualDisplays { get; init; } = new();
    public List<string> Antivirus { get; init; } = new();
    public bool VddBound { get; init; }
    public bool TasksOk { get; init; }
    public bool ImuFound { get; init; }
    public double? BackupAgeDays { get; init; }
    public int RecommendedScreens { get; init; }
}

public enum DoctorLevel { Info, Warn, Fail }
public sealed record DoctorFinding(DoctorLevel Level, string Code, string Message, string Action);

public static class Doctor
{
    public const int MinOsBuild = 19041;                  // 和安装包 MinVersion 一致

    public static List<DoctorFinding> Evaluate(DoctorFacts f)
    {
        var r = new List<DoctorFinding>();
        void Add(DoctorLevel l, string c, string m, string a = "") => r.Add(new(l, c, m, a));
        var real = f.Monitors.Where(m => m.Role is "Main" or "Other").ToList();
        var glasses = f.Monitors.FirstOrDefault(m => m.Role == "Glasses");
        var main = real.FirstOrDefault(m => m.Primary) ?? real.FirstOrDefault(m => m.Attached);

        if (f.OsBuild is > 0 and < MinOsBuild)
            Add(DoctorLevel.Fail, "OS_TOO_OLD", $"系统版本太旧（{f.OsBuild}），LumeSpatial 需要 Windows 10 2004 或更新", "升级 Windows");
        if (f.SmartAppControl == 1)
            Add(DoctorLevel.Fail, "SMART_APP_CONTROL", "Windows「智能应用控制」已开启，没有代码签名的 LumeSpatial 会被直接拦住", "正式发布要靠代码签名解决；测试时可在 Windows 安全中心关闭");
        else if (f.SmartAppControl == 2)
            Add(DoctorLevel.Warn, "SMART_APP_CONTROL_EVAL", "Windows「智能应用控制」处于评估模式，以后可能自动开启并拦住 LumeSpatial");
        if (f.RemoteSession)
            Add(DoctorLevel.Fail, "REMOTE_SESSION", "现在是远程桌面连接，抓屏和显示设置都不可用", "请在电脑本机上运行 LumeSpatial");
        if (f.PowerShellPolicy is "Restricted" or "AllSigned")
            Add(DoctorLevel.Fail, "PS_POLICY", $"组策略限制了 PowerShell（{f.PowerShellPolicy}），驱动安装和虚拟屏开关脚本可能无法运行", "联系电脑管理员；公司管理的电脑常见");

        if (!f.VddBound)
            Add(DoctorLevel.Fail, "DRIVER_MISSING", "没有装好 LumeSpatial 显示驱动，眼镜里不会多出屏幕", "重新运行 LumeSpatial 安装程序");
        if (!f.TasksOk)
            Add(DoctorLevel.Fail, "TASKS_MISSING", "虚拟屏开关任务不存在", "重新运行 LumeSpatial 安装程序");

        if (main == null)
            Add(DoctorLevel.Fail, "NO_MAIN_SCREEN", "找不到电脑屏幕");
        else
        {
            if (main.H > main.W)
                Add(DoctorLevel.Warn, "MAIN_PORTRAIT", "主屏是竖屏：眼镜里的主屏会缩小显示，不是一比一清晰", "把主屏转回横屏效果最好");
            else if (!main.Has1080)
                Add(DoctorLevel.Warn, "MAIN_NO_1080", $"主屏不支持 1920×1080（现在 {main.W}×{main.H}）：眼镜里的主屏会缩放显示，字没那么清楚");
            else if (!main.Has1080At60)
                Add(DoctorLevel.Info, "MAIN_NO_60HZ", "主屏 1920×1080 没有 60Hz，会用最接近的刷新率");
        }

        foreach (var m in f.Monitors.Where(m => m.Attached && m.Capture != null && m.Capture != "OK"))
            Add(m.Role == "Main" || m.Primary ? DoctorLevel.Fail : DoctorLevel.Warn, "CAPTURE_FAILED",
                $"{m.EdidName ?? m.HwId} 抓屏失败：{m.Capture}", "更新显卡驱动；双显卡电脑可在「设置 > 系统 > 屏幕 > 显示卡」里给 LumeSpatial 选集成显卡再试");
        foreach (var m in f.Monitors.Where(m => m.Attached && m.Hdr))
            Add(DoctorLevel.Warn, "HDR_ON", $"{m.EdidName ?? m.HwId} 开着 HDR，LumeSpatial 还没有在 HDR 屏上实测，颜色可能不对", "遇到颜色异常时先关闭 HDR");

        var adapters = f.Monitors.Where(m => m.Attached && m.Adapter != null).Select(m => m.Adapter!).Distinct().ToList();
        if (adapters.Count > 1)
            Add(DoctorLevel.Warn, "MULTI_GPU_OUTPUTS", $"屏幕接在不同显卡上（{string.Join("、", adapters)}），画面要走内存中转，会比较吃性能，这种情况还没实测");
        if (f.Gpus.Count == 0)
            Add(DoctorLevel.Fail, "NO_GPU", "读不到显卡信息", "安装或更新显卡驱动");

        if (f.OtherVirtualDisplays.Count > 0)
            Add(DoctorLevel.Warn, "OTHER_VIRTUAL_DISPLAY", $"电脑上有别的虚拟显示器（{string.Join("、", f.OtherVirtualDisplays)}，常见于向日葵、Parsec 等），和 LumeSpatial 同时使用还没充分实测");
        var extra = real.Where(m => m.Attached && m != main).ToList();
        if (extra.Count > 0)
            Add(DoctorLevel.Info, "EXTRA_SCREENS", $"还接着 {extra.Count} 块其他屏幕，LumeSpatial 开启时鼠标进不去这些屏");

        if (glasses == null)
            Add(DoctorLevel.Info, "GLASSES_ABSENT", "现在没检测到眼镜（显示）", "要完整检查，请插上眼镜后再运行一次");
        else
        {
            if (glasses.Attached && (glasses.W, glasses.H) != (ScreenModel.ScreenW, ScreenModel.ScreenH))
                Add(DoctorLevel.Warn, "GLASSES_RES", $"眼镜分辨率是 {glasses.W}×{glasses.H}，不是 1920×1080，画面不是一比一");
            if (!f.ImuFound)
                Add(DoctorLevel.Fail, "IMU_MISSING", "检测到眼镜屏幕，但找不到转头传感器", "换 USB-C 口或换线（线或口可能只接了显示信号）");
        }

        if (f.BackupAgeDays is double days)
            Add(days > 1 ? DoctorLevel.Warn : DoctorLevel.Info, "STALE_BACKUP", $"有 {days:F1} 天前没恢复的显示设置备份，下次打开 LumeSpatial 时会按它恢复");

        foreach (var a in f.Antivirus.Where(a => !a.Contains("Defender", StringComparison.OrdinalIgnoreCase)))
            Add(DoctorLevel.Info, "ANTIVIRUS", $"安装了 {a}：没有代码签名时可能拦截 LumeSpatial 或驱动安装");
        return r;
    }

    /// <summary>一行结论：有 Fail = 不能用；有 Warn = 能用但有风险</summary>
    public static string Verdict(IEnumerable<DoctorFinding> fs)
    {
        var list = fs.ToList();
        if (list.Any(x => x.Level == DoctorLevel.Fail)) return "不通过：这台电脑现在不能正常使用 LumeSpatial";
        if (list.Any(x => x.Level == DoctorLevel.Warn)) return "基本通过：能用，但有下面这些风险";
        return "通过";
    }
}
