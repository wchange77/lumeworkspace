// SPDX-License-Identifier: GPL-3.0-only
// 眼镜转头传感器（USB HID，VID/PID/接口号由 GlassesProfile 外部配置提供），约 500 包/秒。
//   Report 0x03（新固件）：[4:20] = 四元数 w,x,y,z，各 int32 大端 ÷ 2^30
//   Report 0x02（旧固件）：float32 小端，f3/f4/f5 = 陀螺仪 °/s（f5 左右、f3 抬头低头），要自己积分、启动后约 1 秒采零偏
// 插入时眼镜要静止（内部姿态解算可能发散，读数会变成 1e35 之类，由 ValidAngle 判出）。
using HidSharp;

namespace LumeSpatial.Core;

public interface IHeadSource
{
    HeadState Get();
    void Recalibrate();
    void Stop();
}

/// <summary>转头传感器快照。Connected = HID 句柄开着；Ready = 已能给角度（新格式立即就绪，旧格式采完零偏）；
/// Yaw 左转为正（度，±180）；Pitch 抬头为正（目前只记录，不参与渲染——屏只横排）；Rate = 包/秒；
/// LastPacketAge = 距上一包秒数（没收过 = ∞）；Format = 3 四元数 / 2 陀螺仪 / 0 还不知道</summary>
public readonly record struct HeadState(bool Connected, bool Ready, double Yaw, double Pitch, double Rate,
                                        long Frames, double LastPacketAge, string Error, int Format);

public sealed class ImuReader : IHeadSource
{
    readonly object _lock = new();
    readonly Thread _thread;
    volatile bool _stop, _recal;
    bool _connected;
    string _error = "";
    int _format;
    long _frames;
    double _rate;
    DateTime _lastPacket = DateTime.MinValue;
    double _yaw, _pitch;
    // 旧格式积分状态
    readonly double[] _bias = new double[3];
    int _biasN;
    bool _biasDone;
    double _rawYaw, _rawPitch, _still;
    DateTime? _lastT;
    readonly HashSet<(byte, int)> _seen = new();

    public ImuReader(bool start = true)
    {
        _thread = new Thread(Run) { IsBackground = true, Name = "LumeSpatial IMU" };
        if (start) _thread.Start();
    }

    public HeadState Get()
    {
        lock (_lock)
        {
            double age = _lastPacket == DateTime.MinValue ? double.PositiveInfinity : (DateTime.UtcNow - _lastPacket).TotalSeconds;
            return new HeadState(_connected, _biasDone && _frames > 0, _yaw, _pitch, _rate, _frames, age, _error, _format);
        }
    }

    public void Recalibrate() => _recal = true;
    public void Stop() => _stop = true;

    /// <summary>当前插着的眼镜传感器接口（配置里的接口号，不是 Col 子集合）。没有眼镜配置时返回 null</summary>
    public static HidDevice? FindDevice()
    {
        var p = GlassesProfile.Current;
        if (!p.HasHid) return null;
        try
        {
            return DeviceList.Local.GetHidDevices(p.HidVid, p.HidPid)
                .FirstOrDefault(d => (p.HidInterface.Length == 0 || d.DevicePath.Contains(p.HidInterface, StringComparison.OrdinalIgnoreCase))
                                     && !d.DevicePath.Contains("col", StringComparison.OrdinalIgnoreCase));
        }
        catch { return null; }
    }

    void SetState(bool connected, string error)
    {
        lock (_lock) { _connected = connected; _error = error; }
    }

    void Run()
    {
        var buf = new byte[256];
        int n = 0;
        var cntT = DateTime.UtcNow;
        while (!_stop)
        {
            var dev = FindDevice();
            if (dev is null)
            {
                SetState(false, GlassesProfile.Current.HasHid ? "没找到眼镜的转头传感器" : $"缺少眼镜配置 {GlassesProfile.FileName}");
                Thread.Sleep(1000); continue;
            }
            HidStream? s = null;
            try
            {
                if (!dev.TryOpen(out s)) { SetState(false, "转头传感器打不开"); Thread.Sleep(1000); continue; }
                s.ReadTimeout = 100;
                if (buf.Length < dev.GetMaxInputReportLength()) buf = new byte[dev.GetMaxInputReportLength()];
                var opened = DateTime.UtcNow;
                _lastT = null;
                lock (_lock) { _connected = true; _error = ""; }
                Log.Write($"[转头] 已打开 {dev.DevicePath}");
                while (!_stop)
                {
                    int len;
                    try { len = s.Read(buf, 0, buf.Length); }
                    catch (TimeoutException) { len = 0; }
                    var now = DateTime.UtcNow;
                    if (len <= 0)
                    {
                        // 句柄开着但一直没数据（眼镜熄屏后再亮等）→ 重开句柄触发数据流
                        DateTime lp;
                        lock (_lock) lp = _lastPacket;
                        if ((lp > opened && (now - lp).TotalSeconds > 6) || (lp <= opened && (now - opened).TotalSeconds > 6))
                        {
                            Log.Write("[转头] 6 秒没数据，重开");
                            break;
                        }
                        continue;
                    }
                    if (_recal) { _recal = false; ResetIntegration(); }
                    var raw = buf.AsSpan(0, len);
                    if (_seen.Add((raw[0], len))) Log.Write($"[转头] 收到报文 ID=0x{raw[0]:X2} 长度 {len}");
                    if (raw[0] == 0x03) ParseFmt3(raw);
                    else if (raw[0] == 0x02 && len >= 45) ParseFmt2(raw, now);
                    else continue;
                    _lastT = now;
                    n++;
                    lock (_lock) { _frames++; _lastPacket = now; }
                    if ((now - cntT).TotalSeconds >= 1)
                    {
                        lock (_lock) _rate = n / (now - cntT).TotalSeconds;
                        n = 0;
                        cntT = now;
                    }
                }
            }
            catch (Exception e)
            {
                SetState(false, "转头传感器读取出错");
                Log.Write("[转头] 读取异常: " + e.Message);
                Thread.Sleep(500);
            }
            finally { s?.Dispose(); }
        }
    }

    void ResetIntegration()
    {
        Array.Clear(_bias);
        _biasN = 0;
        lock (_lock) { if (_format == 2) _biasDone = false; }
    }

    void ParseFmt3(ReadOnlySpan<byte> raw)
    {
        if (HeadMath.QuatQ30(raw) is not { } q) return;
        double y = HeadMath.QuatYaw(q), p = HeadMath.QuatPitch(q);
        lock (_lock) { _format = 3; _biasDone = true; _yaw = y; _pitch = p; }
    }

    void ParseFmt2(ReadOnlySpan<byte> raw, DateTime now)
    {
        Span<double> f = stackalloc double[9];
        for (int i = 0; i < 9; i++) f[i] = BitConverter.ToSingle(raw.Slice(9 + 4 * i, 4));
        double dt = _lastT is DateTime t ? (now - t).TotalSeconds : 0;
        lock (_lock) _format = 2;
        if (!(dt > 0 && dt < 0.2)) return;
        double gx = f[3], gy = f[4], gz = f[5];
        if (!_biasDone)
        {
            // 启动/校准后静止约 1 秒采零偏
            _bias[0] += (gx - _bias[0]) / (_biasN + 1);
            _bias[1] += (gy - _bias[1]) / (_biasN + 1);
            _bias[2] += (gz - _bias[2]) / (_biasN + 1);
            if (++_biasN >= 500) { lock (_lock) _biasDone = true; _rawYaw = 0; _rawPitch = 0; }
            return;
        }
        double mag = Math.Sqrt(gx * gx + gy * gy + gz * gz);
        if (mag < 0.6) { _still += dt; if (_still > 2) for (int k = 0; k < 3; k++) _bias[k] += (f[3 + k] - _bias[k]) * 0.0002; }
        else _still = 0;
        _rawYaw += (gz - _bias[2]) * dt;
        _rawPitch += (gx - _bias[0]) * dt;
        lock (_lock) { _yaw = HeadMath.Wrap180(_rawYaw); _pitch = _rawPitch; }
    }
}

/// <summary>无眼镜测试：yaw = amp·sin(2πt/T)。【交接 KI-12】目前没有地方用到（可接到一个调试命令行参数上，没眼镜也能看转头效果）</summary>
public sealed class FakeHead(double amp = 50, double period = 8) : IHeadSource
{
    DateTime? _t0;
    public HeadState Get()
    {
        _t0 ??= DateTime.UtcNow;
        double t = (DateTime.UtcNow - _t0.Value).TotalSeconds;
        double y = amp * Math.Sin(2 * Math.PI * t / period);
        return new HeadState(true, true, y, 0, 500, (long)(t * 500), 0, "", 0);
    }
    public void Recalibrate() { }
    public void Stop() { }
}
