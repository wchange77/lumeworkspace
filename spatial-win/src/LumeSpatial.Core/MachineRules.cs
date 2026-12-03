// 与具体电脑有关的判断规则（v1.0.8）。全部是纯函数，用模拟电脑做单元测试，不需要真实硬件。
using System.Text.RegularExpressions;

namespace LumeSpatial.Core;

/// <summary>显示操作接口。正式运行用 Win32 实现，测试用模拟电脑实现。</summary>
public interface IDisplayBackend
{
    List<DisplayInfo> Enumerate();
    HashSet<(int w, int h, int hz)> Modes(string name);
    string? MonitorName(string name);
    int? GetScale(string name);
    bool SetScale(string name, int percent);
    /// <summary>暂存一块屏的设置，Commit 才生效。返回 0 成功，非 0 为 Windows 错误码（如 -2 = 不支持这个模式）</summary>
    int Stage(string name, Placement p, int? hz);
    int Commit();
    void DisplaySwitch(string mode);
    void Delay(int ms);
}

/// <summary>主屏运行时用的模式。Keep = 不能切到 1920×1080，保持现有分辨率（渲染时等比缩放放进 1920×1080 的位置）</summary>
public sealed record MainMode(int W, int H, int? Hz, bool Keep, string Why);

public static class MachineRules
{
    /// <summary>选主屏模式。产品要求 1920×1080；刷新率优先 60，但很多高刷屏没有 60（v1.0.7 以前写死 60，这些电脑切换失败）</summary>
    public static MainMode PickMainMode(DisplayInfo main, IReadOnlyCollection<(int w, int h, int hz)> modes)
    {
        if (main.H > main.W)
            return new(main.W, main.H, null, true, "主屏是竖屏");
        var fhd = modes.Where(m => m.w == ScreenModel.ScreenW && m.h == ScreenModel.ScreenH).Select(m => m.hz).ToList();
        if (fhd.Count == 0)
            return new(main.W, main.H, null, true, "主屏不支持 1920×1080");
        int hz = fhd.OrderBy(f => Math.Abs(f - 60)).ThenByDescending(f => f).First();
        return new(ScreenModel.ScreenW, ScreenModel.ScreenH, hz, false, "");
    }

    /// <summary>是不是独立显卡。不能只看显存：AMD 核显可在 BIOS 里划走 2GB 以上，也会报成"专用显存"，会误推荐 3 块屏</summary>
    public static bool IsDiscreteGpu(string name, uint vendorId, long dedicatedBytes)
    {
        if (dedicatedBytes < 2L << 30) return false;
        if (vendorId == 0x10DE) return true;                     // NVIDIA 只有独显
        if (vendorId == 0x8086)                                  // Intel：只有 Arc A/B 系列是独显
            return Regex.IsMatch(name, @"\bArc\b.*\b[AB]\d{2,3}", RegexOptions.IgnoreCase);
        if (vendorId == 0x1002)                                  // AMD：核显名字没有型号，或是 680M/780M/890M 这类
            return !Regex.IsMatch(name, @"Radeon(\(TM\))?\s+Graphics|Vega|\b\d{3}M\b", RegexOptions.IgnoreCase);
        return false;                                            // 其他厂商（含远程桌面的虚拟显卡）不算
    }

    /// <summary>注册表 Enum\ROOT\DISPLAY 里的一项是不是已绑定驱动的 LumeSpatial 虚拟屏。
    /// 不能看配置文件在不在：驱动安装失败时配置文件已经写好，会一直误报"已安装"</summary>
    public static bool IsBoundVddDevice(IEnumerable<string>? hardwareIds, string? driverKey) =>
        !string.IsNullOrEmpty(driverKey) && hardwareIds != null &&
        hardwareIds.Any(h => string.Equals(h, @"Root\MttVDD", StringComparison.OrdinalIgnoreCase));
}

/// <summary>布局自动修正的限流。Windows 不接受目标布局时，原来每 10 秒重排 5 次、永不停止，屏幕一直闪。
/// 现在：10 秒内超过 5 次算一轮；连续两轮修不好就彻底停手，直到下一次开启扩展屏</summary>
public sealed class RelayoutLimiter
{
    readonly List<DateTime> _recent = new();
    int _rounds;
    public bool GaveUp => _rounds >= 2;

    public bool Allow(DateTime now)
    {
        if (GaveUp) return false;
        _recent.RemoveAll(t => (now - t).TotalSeconds > 10);
        if (_recent.Count >= 5)
        {
            _rounds++;
            _recent.Clear();
            return false;
        }
        _recent.Add(now);
        return true;
    }

    public void Reset() { _recent.Clear(); _rounds = 0; }
}
