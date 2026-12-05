// 屏幕数量 / 位置 / 画布：与产品定义 5.3、Mac 正式版 State.swift / Engine.swift 一致。
namespace LumeSpatial.Core;

public enum Side { Left, Right }
public enum Fix1 { Head, Space }        // 1 块屏：固定在眼前 / 固定在空中

public static class ScreenModel
{
    public const int ScreenW = 1920, ScreenH = 1080;
    public const int GapPx = 40;                      // Mac 版相邻两屏之间的黑缝（实际用设置 gapPx）
    public const int PitchPx = ScreenW + GapPx;
    public const double FovDiagDeg = 47.0;            // 眼镜标称对角视场角

    /// <summary>屏位置：-1 左、0 主屏、1 右（从左到右排序）</summary>
    public static int[] Positions(int count, Side side) => count switch
    {
        <= 1 => new[] { 0 },
        2 => side == Side.Right ? new[] { 0, 1 } : new[] { -1, 0 },
        _ => new[] { -1, 0, 1 },
    };

    /// <summary>减屏/加屏规则（产品定义 5.3）：3→2 去掉左边那块，副屏留在右边。返回 (新数量, 新副屏位置)</summary>
    public static (int count, Side side) ChangeCount(int count, Side side, int want)
    {
        want = Math.Clamp(want, 1, 3);
        if (count == 3 && want == 2) side = Side.Right;
        return (want, side);
    }

    public static string Name(int pos) => pos switch { 0 => "主屏", < 0 => "左边的副屏", _ => "右边的副屏" };

    /// <summary>把一块屏放进 1920×1080 的位置。正常就是 1:1；主屏切不到 1920×1080 或是竖屏时等比缩放并居中。
    /// 原来按实际像素直接画，2560 宽的主屏会盖住旁边的副屏，鼠标位置也对不上（v1.0.8）</summary>
    public static (float X, float Y, float W, float H, float Scale) FitSlot(int w, int h)
    {
        if (w == ScreenW && h == ScreenH || w <= 0 || h <= 0) return (0, 0, ScreenW, ScreenH, 1f);
        float s = Math.Min(ScreenW / (float)w, ScreenH / (float)h);
        float fw = w * s, fh = h * s;
        return ((ScreenW - fw) / 2, (ScreenH - fh) / 2, fw, fh, s);
    }

    /// <summary>默认水平灵敏度（像素/度）：1920 / 41.5° ≈ 46.3</summary>
    public static double DefaultGain => ScreenW / HeadMath.HfovFromDiag(FovDiagDeg);
}

/// <summary>画布：屏按位置从左到右排，左右两端各留 margin 像素空白。
/// 默认一块屏宽（Mac 版做法，1 块屏"固定在空中"必须有，否则转头看不偏）；
/// 多屏时用户 2026-10-23 实测嫌两侧黑边 → 默认 0，转到头画面停在最边上那块屏（同测试版）。
/// 屏间黑缝 gap：Mac 版 40px；用户 2026-10-26 实测嫌粗，要两块屏连在一起 → 设置默认 0。
/// 画布坐标单位 = 桌面像素；渲染时视窗左边 vx 落在画布上，屏 pos 画在眼镜上的 x = X(pos) − vx。</summary>
public sealed class ScreenCanvas
{
    public readonly int[] Positions;
    public readonly int Min;
    public readonly int Margin, Gap;
    public int Pitch => ScreenModel.ScreenW + Gap;    // 相邻两屏在画布上的间距

    /// <param name="margin">两端留白；负数 = 一块屏宽</param>
    public ScreenCanvas(int[] positions, int margin = -1, int gap = ScreenModel.GapPx)
    {
        Positions = positions;
        Min = positions.Min();
        Gap = Math.Max(0, gap);
        Margin = margin < 0 ? Pitch : margin;
    }

    /// <summary>多屏按配置留边，1 块屏固定留一块屏宽</summary>
    public static ScreenCanvas For(int[] positions, int multiMargin, int gap = ScreenModel.GapPx) =>
        new(positions, positions.Length == 1 ? -1 : multiMargin, gap);

    public double Width => 2 * Margin + Positions.Length * Pitch - Gap;

    /// <summary>位置 pos 那块屏在画布上的左边 x</summary>
    public double X(int pos) => Margin + (pos - Min) * Pitch;

    /// <summary>视窗 vx 中心最靠近哪块屏；离屏太远（看向空白处）返回 null。目前只有单元测试在用（程序里未调用）</summary>
    public int? InView(double vx)
    {
        double c = vx + ScreenModel.ScreenW / 2.0;
        int best = Positions[0];
        double bestD = double.MaxValue;
        foreach (int p in Positions)
        {
            double d = Math.Abs(X(p) + ScreenModel.ScreenW / 2.0 - c);
            if (d < bestD) { bestD = d; best = p; }
        }
        return bestD > ScreenModel.ScreenW * 0.75 ? null : best;
    }
}
