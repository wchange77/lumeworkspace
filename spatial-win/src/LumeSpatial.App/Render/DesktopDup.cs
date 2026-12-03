// 抓一块屏的画面（DXGI 桌面复制）。交接说明 6.2 第 2 条「GPU 零拷贝」：
//   同一显卡：复制帧 → CopyResource 到本设备的纹理 → 直接拿来画，全程不经过内存（测试版 V0.3.12 实测双屏动画 41.7 → 57.3 帧）
//   不同显卡（个别独显本：虚拟屏挂在另一块卡上）：退回 复制帧 → staging → 内存 → 上传，能用但慢
// 看不见的屏 1 秒后断开复制（测试版 V0.3.14：复制会话开着时 Windows 每次变化都要为它准备帧；重连只要 1–2ms）。
using LumeSpatial.Core;
using Vortice.Direct3D11;
using Vortice.DXGI;

namespace LumeSpatial.App.Render;

public sealed class DesktopDup : IDisposable
{
    public readonly string DeviceName;
    public readonly int W, H;
    public ID3D11Texture2D Texture { get; }
    public ID3D11ShaderResourceView Srv { get; }
    public bool HasFrame { get; private set; }
    public string Backend => _dup == null ? (_idleClosed ? "闲置断开" : "重建中") : _cross ? "跨显卡" : "GPU";
    public double Fps { get; private set; }

    readonly Gpu _gpu;
    IDXGIOutput1? _output;
    ID3D11Device? _srcDevice;            // 跨显卡时：屏所在显卡的设备
    ID3D11DeviceContext? _srcCtx;
    ID3D11Texture2D? _staging;
    bool _cross;
    IDXGIOutputDuplication? _dup;
    DateTime _nextRetry, _inactiveSince = DateTime.MaxValue;
    bool _idleClosed, _mismatchLogged;
    int _errors, _n;
    DateTime _fpsT = DateTime.UtcNow;

    public DesktopDup(Gpu gpu, IDXGIFactory1 factory, DisplayInfo mon)
    {
        _gpu = gpu;
        DeviceName = mon.Name;
        (W, H) = (mon.W, mon.H);
        (Texture, Srv) = gpu.CreateTexture(W, H);
        FindOutput(factory);
        SeedWithGdi(mon);
        Open();
    }

    void FindOutput(IDXGIFactory1 factory)
    {
        var renderLuid = _gpu.Adapter.Description1.Luid;
        for (uint i = 0; factory.EnumAdapters1(i, out var ad).Success; i++)
        {
            for (uint j = 0; ad!.EnumOutputs(j, out var o).Success; j++)
            {
                if (o!.Description.DeviceName == DeviceName)
                {
                    _output = o.QueryInterface<IDXGIOutput1>();
                    o.Dispose();
                    var luid = ad.Description1.Luid;
                    _cross = luid.LowPart != renderLuid.LowPart || luid.HighPart != renderLuid.HighPart;
                    if (_cross)
                    {
                        Log.Write($"[捕获] {DeviceName} 在另一块显卡（{ad.Description1.Description}），走内存中转");
                        D3D11.D3D11CreateDevice(ad, Vortice.Direct3D.DriverType.Unknown, DeviceCreationFlags.BgraSupport, new[] { Vortice.Direct3D.FeatureLevel.Level_11_0 },
                                                out ID3D11Device d, out ID3D11DeviceContext c).CheckError();
                        _srcDevice = d; _srcCtx = c;
                        _staging = d!.CreateTexture2D(new Texture2DDescription
                        {
                            Width = (uint)W, Height = (uint)H, MipLevels = 1, ArraySize = 1, Format = Format.B8G8R8A8_UNorm,
                            SampleDescription = new SampleDescription(1, 0), Usage = ResourceUsage.Staging, CPUAccessFlags = CpuAccessFlags.Read,
                        });
                    }
                    ad.Dispose();
                    return;
                }
                o.Dispose();
            }
            ad.Dispose();
        }
        throw new SpatialException($"显卡里找不到 {DeviceName}");
    }

    /// <summary>刚开复制时桌面若静止不动 DXGI 不出帧 → 先用 GDI 截一张垫底（只在开头一次，约 10ms）</summary>
    void SeedWithGdi(DisplayInfo mon)
    {
        try
        {
            var px = GdiGrab.Grab(mon.X, mon.Y, W, H);
            if (px == null) return;
            _gpu.Ctx.UpdateSubresource(px, Texture, 0, (uint)W * 4, 0);
            HasFrame = true;
        }
        catch (Exception e) { Log.Write($"[捕获] {DeviceName} GDI 垫底失败: {e.Message}"); }
    }

    void Open()
    {
        Close();
        try
        {
            _dup = _srcDevice != null ? _output!.DuplicateOutput(_srcDevice) : _output!.DuplicateOutput(_gpu.Device);
            _idleClosed = false;
        }
        catch (Exception e)
        {
            _dup = null;
            _errors++;
            _nextRetry = DateTime.UtcNow.AddSeconds(0.5);
            if (_errors <= 3 || _errors % 20 == 0) Log.Write($"[捕获] {DeviceName} 建立复制失败（第 {_errors} 次）: {e.Message}");
        }
    }

    void Close()
    {
        _dup?.Dispose();
        _dup = null;
    }

    /// <summary>看得见才抓；看不见超过 1 秒断开复制</summary>
    public void SetActive(bool on)
    {
        var now = DateTime.UtcNow;
        if (on) { _inactiveSince = DateTime.MaxValue; return; }
        if (_inactiveSince == DateTime.MaxValue) _inactiveSince = now;
        else if (_dup != null && (now - _inactiveSince).TotalSeconds > 1.0)
        {
            Close();
            _idleClosed = true;
        }
    }

    /// <summary>有新画面就拷进 Texture 并返回 true</summary>
    public bool Poll()
    {
        if (_dup == null)
        {
            if (DateTime.UtcNow < _nextRetry) return false;
            Open();                        // 闲置断开后回到视野 / UAC、锁屏、分辨率变化后失效 → 重建
            if (_dup == null) return false;
        }
        var r = _dup.AcquireNextFrame(0, out var info, out var res);
        if (r.Code == Vortice.DXGI.ResultCode.WaitTimeout.Code) return false;
        if (r.Failure)
        {
            Log.Write($"[捕获] {DeviceName} 取帧失败 0x{r.Code:X8}，重建");
            Close();
            _nextRetry = DateTime.UtcNow.AddSeconds(0.5);
            return false;
        }
        bool got = false;
        try
        {
            if (info.LastPresentTime != 0)            // 只是指针动了不算新画面
            {
                using var src = res!.QueryInterface<ID3D11Texture2D>();
                var sd = src.Description;
                // 尺寸或格式不一致时 CopyResource 不报错、什么都不做，表现就是"这块屏一直黑或不更新"，必须记下来
                if (sd.Width != (uint)W || sd.Height != (uint)H || sd.Format != Format.B8G8R8A8_UNorm)
                {
                    if (!_mismatchLogged) Log.Write($"[捕获] {DeviceName} 抓到的画面是 {sd.Width}×{sd.Height} {sd.Format}，期望 {W}×{H} B8G8R8A8，这块屏不会更新");
                    _mismatchLogged = true;
                    return false;
                }
                if (!_cross)
                    _gpu.Ctx.CopyResource(Texture, src);
                else
                {
                    _srcCtx!.CopyResource(_staging!, src);
                    var map = _srcCtx.Map(_staging!, 0, MapMode.Read);
                    try { _gpu.Ctx.UpdateSubresource(Texture, 0, null, map.DataPointer, map.RowPitch, 0); }
                    finally { _srcCtx.Unmap(_staging!, 0); }
                }
                got = true;
            }
        }
        finally
        {
            res?.Dispose();
            _dup.ReleaseFrame();
        }
        if (got)
        {
            HasFrame = true;
            _n++;
            var now = DateTime.UtcNow;
            if ((now - _fpsT).TotalSeconds >= 1) { Fps = _n / (now - _fpsT).TotalSeconds; _n = 0; _fpsT = now; }
        }
        return got;
    }

    public void Dispose()
    {
        Close();
        Srv.Dispose();
        Texture.Dispose();
        _output?.Dispose();
        _staging?.Dispose();
        _srcCtx?.Dispose();
        _srcDevice?.Dispose();
    }
}
