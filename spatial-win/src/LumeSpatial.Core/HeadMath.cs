// 转头算法：逐行翻译自 LumeSpatial 测试版 head_tracking.py（与 Mac 版 HeadTracking.swift 同源），参数保持一致。
namespace LumeSpatial.Core;

public static class HeadMath
{
    public static double Clamp(double v, double lo, double hi) => Math.Max(lo, Math.Min(hi, v));

    /// <summary>折回 [-180, 180)。所有角度差都必须过它：摘下眼镜转几圈再戴上，未折回的角度会累加到几百度，画面卡在边界。</summary>
    public static double Wrap180(double d)
    {
        double r = (d + 180.0) % 360.0;
        if (r < 0) r += 360.0;
        return r - 180.0;
    }

    /// <summary>对角视场角 → 水平视场角（平面成像近似）。47° → 约 41.5°</summary>
    public static double HfovFromDiag(double diagDeg, double aspectW = 16, double aspectH = 9)
    {
        double diag = Math.Sqrt(aspectW * aspectW + aspectH * aspectH);
        return 2 * Math.Atan(Math.Tan(diagDeg * Math.PI / 180 / 2) * aspectW / diag) * 180 / Math.PI;
    }

    public static bool ValidAngle(double? v) => v is double d && double.IsFinite(d) && Math.Abs(d) <= 1e6;

    /// <summary>[4:20] 四元数 (w,x,y,z)，各 int32 大端 / 2^30；不是单位四元数（模长偏离 1 超过 3%）返回 null。
    /// <paramref name="raw"/> 含 Report ID 首字节。</summary>
    public static (double w, double x, double y, double z)? QuatQ30(ReadOnlySpan<byte> raw)
    {
        if (raw.Length < 20) return null;
        double w = Q(raw, 4), x = Q(raw, 8), y = Q(raw, 12), z = Q(raw, 16);
        if (Math.Abs(w * w + x * x + y * y + z * z - 1.0) > 0.03) return null;
        return (w, x, y, z);
    }

    static double Q(ReadOnlySpan<byte> b, int i) => System.Buffers.Binary.BinaryPrimitives.ReadInt32BigEndian(b.Slice(i, 4)) / 1073741824.0;

    /// <summary>世界 Z 轴航向角（度，左转为正）。传感器在镜架内倾斜安装（roll≈50°），不能直接取单个分量。</summary>
    public static double QuatYaw((double w, double x, double y, double z) q)
        => Math.Atan2(2 * (q.w * q.z + q.x * q.y), 1 - 2 * (q.y * q.y + q.z * q.z)) * 180 / Math.PI;

    /// <summary>抬头为正（Mac 版 2026-10-10 佩戴标定：眼镜传感器 x 轴 ≈ 头部左右轴）</summary>
    public static double QuatPitch((double w, double x, double y, double z) q)
        => Math.Atan2(2 * (q.w * q.x + q.y * q.z), 1 - 2 * (q.x * q.x + q.y * q.y)) * 180 / Math.PI;

    public static double? QuatQ30Yaw(ReadOnlySpan<byte> raw) => QuatQ30(raw) is { } q ? QuatYaw(q) : null;
}

/// <summary>1€ 滤波（Casiez 2012）：cutoff = min_cutoff + beta·|速度|。输入为度，内部状态折回 ±180°。</summary>
public sealed class OneEuroFilter
{
    public double MinCutoff, Beta, DCutoff;
    public double? X { get; private set; }
    double _dx;

    public OneEuroFilter(double minCutoff = 0.4, double beta = 0.08, double dCutoff = 1.0)
    {
        MinCutoff = minCutoff; Beta = beta; DCutoff = dCutoff;
    }

    static double Alpha(double cutoff, double dt)
    {
        double tau = 1.0 / (2.0 * Math.PI * cutoff);
        return 1.0 / (1.0 + tau / dt);
    }

    public void Reset(double? x = null) { X = x; _dx = 0; }

    public double Step(double v, double dt)
    {
        if (X is not double prev || dt <= 0) { X = v; return v; }
        double d = HeadMath.Wrap180(v - prev);          // 角度差走最短路径
        double aD = Alpha(DCutoff, dt);
        _dx = aD * (d / dt) + (1 - aD) * _dx;
        double a = Alpha(MinCutoff + Beta * Math.Abs(_dx), dt);
        double outV = HeadMath.Wrap180(prev + a * d);
        X = outV;
        return outV;
    }
}

/// <summary>消漂移：眼镜（四元数格式）没有磁力计，航向角会自己慢慢转——
/// 测试版 V0.3.14 2026-10-23 日志：头基本不动时约 -1.7°/分，刚插上那几分钟约 -6.6°/分（往一个方向，画面朝右飘）。
/// 做法：每 Window 秒看一次净转动，小于 RateDegPerSec·Window 就当作头没动、是漂移，整段吸收进基准；正常转头远比这快，不受影响。</summary>
public sealed class DriftCompensator(double rateDegPerSec = 0.6, double window = 0.5)
{
    public double RateDegPerSec = rateDegPerSec, Window = window;
    public double Absorbed { get; private set; }        // 累计吸收了多少度（日志用）
    double? _ref;
    double _t0;

    /// <summary>返回这次要吸收进基准的角度（0 = 不吸收）</summary>
    public double Step(double yaw, double t)
    {
        if (RateDegPerSec <= 0) return 0;
        if (_ref is not double r) { _ref = yaw; _t0 = t; return 0; }
        if (t - _t0 < Window) return 0;
        double d = HeadMath.Wrap180(yaw - r);
        _ref = yaw;
        double span = t - _t0;
        _t0 = t;
        if (span > Window * 3 || Math.Abs(d) >= RateDegPerSec * span) return 0;   // 在转头（或中间断过数据）
        Absorbed += d;
        return d;
    }

    public void Reset() => _ref = null;
}

/// <summary>世界固定映射：屏幕钉在空间，转头 1° = 画面反向移动 gain 像素；输出整数像素（文字 1:1 不重采样）。
/// 左转为正 yaw；右转（yaw 减小）→ 视窗向画布右侧移动。</summary>
public sealed class ViewportMapper
{
    public double CanvasW, VpW, Gain;
    public readonly double Hysteresis, Backlash;
    public double? Yaw0 { get; private set; }
    public double? Anchor { get; private set; }
    public int XInt { get; set; }

    public ViewportMapper(double canvasW, double vpW, double gain, double hysteresisPx = 1.0, double backlashDeg = 0.05)
    {
        CanvasW = canvasW; VpW = vpW; Gain = gain;
        Hysteresis = hysteresisPx; Backlash = backlashDeg;
    }

    public double Travel => Math.Max(0, CanvasW - VpW);

    /// <summary>令当前朝向对准画布 targetX</summary>
    public void Recenter(double yaw, double targetX = 0)
    {
        Yaw0 = HeadMath.Wrap180(yaw + targetX / Gain);
        Anchor = HeadMath.Wrap180(yaw);
    }

    /// <summary>把基准跟着平移 d 度（消漂移：头不动时传感器自己慢慢转的那部分不推动画面）</summary>
    public void Shift(double d)
    {
        if (Yaw0 is double y0) Yaw0 = HeadMath.Wrap180(y0 + d);
        if (Anchor is double a) Anchor = HeadMath.Wrap180(a + d);
    }

    public double TargetX(double yaw)
    {
        if (Yaw0 is null) Recenter(yaw);
        return HeadMath.Clamp(HeadMath.Wrap180(Yaw0!.Value - yaw) * Gain, 0, Travel);
    }

    /// <summary>两层防抖：① 间隙跟随（±backlash° 内的微动不推动画面）② 整数像素滞回（不足 hysteresis 像素不动）</summary>
    public int Update(double yaw)
    {
        Anchor ??= yaw;
        double d = HeadMath.Wrap180(yaw - Anchor.Value);
        if (d > Backlash) Anchor = HeadMath.Wrap180(yaw - Backlash);
        else if (d < -Backlash) Anchor = HeadMath.Wrap180(yaw + Backlash);
        double t = TargetX(Anchor.Value);
        if (Math.Abs(t - XInt) >= Hysteresis || t == 0 || t == Travel)
            XInt = (int)Math.Round(t, MidpointRounding.ToEven);   // 银行家舍入，与 Python round() 一致
        return XInt;
    }
}
