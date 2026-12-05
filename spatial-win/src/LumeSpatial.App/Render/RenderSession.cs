// 眼镜画面渲染线程：抓各屏画面 → 按转头角度平移 → 1:1 画到眼镜屏；顺带管鼠标范围、置顶、电脑屏黑幕。
// 清晰度第一：每块屏 1920×1080 与眼镜像素一一对应，平移只走整数像素，不缩放、不重新采样（最近邻）。
using System.Collections.Concurrent;
using System.Diagnostics;
using System.Numerics;
using LumeSpatial.Core;
using Vortice.Direct3D11;
using Vortice.DXGI;
using static LumeSpatial.Core.Native;

namespace LumeSpatial.App.Render;

/// <summary>一次布局对应的渲染参数（加减屏时整体换一份）</summary>
public sealed record SessionConfig(
    IReadOnlyDictionary<int, DisplayInfo> Screens,   // 位置 → 屏（0 = 主屏 = 电脑屏）
    DisplayInfo Glasses,
    bool HeadFixed,                                  // 1 块屏固定在眼前
    double Gain, double DeadzoneDeg, double MinCutoff, double Beta,
    bool VSync, bool LaptopOff, int EdgeMargin, double DriftDegPerSec, int Gap)
{
    public int[] Positions => Screens.Keys.OrderBy(p => p).ToArray();
    public Native.RECT ClipRect => new(Screens.Values.Min(s => s.X), Screens.Values.Min(s => s.Y),
                                       Screens.Values.Max(s => s.X + s.W), Screens.Values.Max(s => s.Y + s.H));
}

/// <summary>渲染线程写、主控线程读的统计（volatile 字段，不加锁）</summary>
public sealed class RenderStats
{
    public volatile int Fps = 60;                // 有效帧率（按 1/60 秒时隙算卡顿，静止时不重画也算流畅）
    public volatile string Captures = "";
    public volatile int TopmostRaised;
    public volatile bool Running;
}

/// <summary>一次"扩展屏开启"对应一个 RenderSession：Engine.BringUp 时 new，TearDown 时 Stop。
/// 所有 D3D/窗口资源都只在渲染线程上创建和使用；外部调用（Toast/Recenter/Reconfigure…）只往 _cmds 里排命令，下一帧执行。
/// 每帧：处理命令 → 守鼠标/置顶/黑幕 → 读转头算视窗 vx → 只抓看得见的屏 → 没变化就跳过 → 画屏 + 指针 + 提示 → Present</summary>
public sealed class RenderSession : IDisposable
{
    readonly IHeadSource _head;
    readonly Thread _thread;
    readonly ConcurrentQueue<Action> _cmds = new();
    volatile bool _stop;
    public readonly RenderStats Stats = new();
    public event Action<string>? Failed;           // 渲染线程起不来（眼镜屏找不到显卡等）

    SessionConfig _cfg;
    ScreenCanvas _canvas;
    ViewportMapper _mapper;
    readonly OneEuroFilter _filter = new();
    readonly DriftCompensator _drift;
    string? _toast;
    DateTime _toastUntil, _calibUntil;
    bool _imuWasOk;

    public RenderSession(SessionConfig cfg, IHeadSource head)
    {
        _cfg = cfg;
        _head = head;
        _drift = new DriftCompensator(cfg.DriftDegPerSec);
        _canvas = ScreenCanvas.For(cfg.Positions, cfg.EdgeMargin, cfg.Gap);
        _mapper = NewMapper(cfg, _canvas);
        _thread = new Thread(Run) { IsBackground = true, Name = "LumeSpatial 渲染", Priority = ThreadPriority.AboveNormal };
        _thread.Start();
    }

    static ViewportMapper NewMapper(SessionConfig c, ScreenCanvas canvas) =>
        new(canvas.Width, ScreenModel.ScreenW, c.Gain, 1.0, c.DeadzoneDeg);

    // ---------------- 外部命令（任意线程） ----------------
    public void Toast(string s, double seconds = 1.8) => _cmds.Enqueue(() => { _toast = s; _toastUntil = DateTime.UtcNow.AddSeconds(seconds); });

    /// <summary>以现在看的方向为正前方（对准主屏）</summary>
    public void Recenter() => _cmds.Enqueue(() =>
    {
        if (_filter.X is double y) _mapper.Recenter(y, _canvas.X(0));
    });

    public void Calibrate(double seconds = 2.0) => _cmds.Enqueue(() =>
    {
        _calibUntil = DateTime.UtcNow.AddSeconds(seconds);
        _head.Recalibrate();
    });

    /// <summary>换布局（加减屏、换副屏位置、电脑屏幕开关）：保持正在看的方向不跳</summary>
    public void Reconfigure(SessionConfig cfg) => _cmds.Enqueue(() => ApplyConfig(cfg));

    public void Stop()
    {
        _stop = true;
        if (Thread.CurrentThread != _thread) _thread.Join(3000);
    }

    public void Dispose() => Stop();

    // ---------------- 渲染线程 ----------------
    Gpu? _gpu;
    IDXGIFactory2? _factory;
    IDXGISwapChain1? _swap;
    ID3D11RenderTargetView? _rtv;
    GlassesWindow? _win;
    Blackout? _blackout;
    readonly Dictionary<int, DesktopDup> _dups = new();
    readonly Dictionary<IntPtr, (ID3D11ShaderResourceView rgba, ID3D11ShaderResourceView? inv, IDisposable[] keep)> _cursorTex = new();
    TextTexture? _msgTex, _toastTex;
    bool _applyPending;

    void ApplyConfig(SessionConfig cfg)
    {
        var old = _canvas;
        int oldX = _mapper.XInt;
        _cfg = cfg;
        _canvas = ScreenCanvas.For(cfg.Positions, cfg.EdgeMargin, cfg.Gap);
        var m = NewMapper(cfg, _canvas);
        double x = oldX + _canvas.X(0) - old.X(0);             // 主屏一直在：以它为参照保持看的方向不跳
        if (_filter.X is double y) m.Recenter(y, x);
        m.XInt = (int)Math.Clamp(x, 0, m.Travel);
        _mapper = m;
        _applyPending = true;
    }

    void SyncResources()
    {
        // 工厂建好后才接入的屏（如加到 3 块时的左屏）旧工厂枚举不到 → 显示布局变了就换新工厂（v1.0.4 实机：左屏黑）
        if (!_factory!.IsCurrent)
        {
            _factory.Dispose();
            _factory = DXGI.CreateDXGIFactory1<IDXGIFactory2>();
        }
        // 屏换了就重建对应的复制；同一块屏保留
        foreach (var pos in _dups.Keys.ToList())
            if (!_cfg.Screens.TryGetValue(pos, out var s) || s.Name != _dups[pos].DeviceName || s.W != _dups[pos].W || s.H != _dups[pos].H)
            {
                _dups[pos].Dispose();
                _dups.Remove(pos);
            }
        foreach (var (pos, s) in _cfg.Screens)
            if (!_dups.ContainsKey(pos))
            {
                try { _dups[pos] = new DesktopDup(_gpu!, _factory!, s); }
                catch (Exception e) { Log.Write($"[渲染] {ScreenModel.Name(pos)} 抓屏建立失败: {e.Message}"); }
            }
        _win!.Place(_cfg.Glasses);
        Stats.Captures = string.Join(" ", _dups.OrderBy(d => d.Key).Select(d => $"{ScreenModel.Name(d.Key)}:{d.Value.Backend}"));
        Log.Write($"[渲染] 屏：{string.Join("，", _cfg.Positions.Select(p => $"{ScreenModel.Name(p)} {_cfg.Screens[p].Name}"))}；眼镜 {_cfg.Glasses.Name}；抓屏 {Stats.Captures}");
    }

    IDXGIAdapter1 AdapterOf(string deviceName)
    {
        for (uint i = 0; _factory!.EnumAdapters1(i, out var ad).Success; i++)
        {
            for (uint j = 0; ad!.EnumOutputs(j, out var o).Success; j++)
            {
                bool hit = o!.Description.DeviceName == deviceName;
                o.Dispose();
                if (hit) return ad;
            }
            ad.Dispose();
        }
        _factory.EnumAdapters1(0, out var first).CheckError();
        Log.Write($"[渲染] 显卡里找不到眼镜屏 {deviceName}，用默认显卡");
        return first!;
    }

    void CreateSwapChain()
    {
        var g = _cfg.Glasses;
        _swap = _factory!.CreateSwapChainForHwnd(_gpu!.Device, _win!.Hwnd, new SwapChainDescription1
        {
            Width = (uint)g.W, Height = (uint)g.H, Format = Format.B8G8R8A8_UNorm, BufferCount = 2,
            BufferUsage = Usage.RenderTargetOutput, SampleDescription = new SampleDescription(1, 0),
            SwapEffect = SwapEffect.FlipDiscard, Scaling = Scaling.Stretch, AlphaMode = AlphaMode.Ignore,
        });
        _factory.MakeWindowAssociation(_win.Hwnd, WindowAssociationFlags.IgnoreAll);
        using var back = _swap.GetBuffer<ID3D11Texture2D>(0);
        _rtv = _gpu.Device.CreateRenderTargetView(back);
    }

    unsafe void Run()
    {
        try
        {
            _factory = DXGI.CreateDXGIFactory1<IDXGIFactory2>();
            _gpu = new Gpu(AdapterOf(_cfg.Glasses.Name));
            Log.Write($"[渲染] 显卡：{_gpu.Adapter.Description1.Description}");
            _win = new GlassesWindow(_cfg.Glasses);
            _blackout = new Blackout();
            CreateSwapChain();
            _msgTex = new TextTexture(_gpu, 28);
            _toastTex = new TextTexture(_gpu, 26);
            SyncResources();
            Stats.Running = true;
            Loop();
        }
        catch (Exception e)
        {
            Log.Write("[渲染] 出错退出: " + e);
            Failed?.Invoke(e.Message);
        }
        finally
        {
            Stats.Running = false;
            ClipCursor(null);
            Cleanup();
        }
    }

    [System.Runtime.InteropServices.DllImport("winmm.dll")] static extern uint timeBeginPeriod(uint ms);
    [System.Runtime.InteropServices.DllImport("winmm.dll")] static extern uint timeEndPeriod(uint ms);

    // 系统计时器默认 15.6ms 一跳：不调到 1ms 的话 Sleep(3)/限帧 Sleep 都会睡成 15.6ms，帧率被卡在约 30（v1.0 实机日志）
    void Loop()
    {
        timeBeginPeriod(1);
        try { LoopBody(); }
        finally { timeEndPeriod(1); }
    }

    unsafe void LoopBody()
    {
        var cursors = new CursorSource();
        var sw = Stopwatch.StartNew();
        double last = 0, lastDraw = -1, fpsT = 0, lastHeadLog = 0, lastSync = 0;
        int missed = 0;
        object? lastSig = null;
        DateTime lastClip = DateTime.MinValue;
        while (!_stop)
        {
            double t = sw.Elapsed.TotalSeconds;
            double dt = t - last;
            last = t;
            missed += Math.Max(0, (int)Math.Round(dt * 60) - 1);           // 这一轮之间漏掉了几个 1/60 秒
            if (t - fpsT >= 1.0)
            {
                Stats.Fps = Math.Clamp((int)Math.Round(60 - missed * (1.0 / (t - fpsT))), 0, 60);
                missed = 0;
                fpsT = t;
            }
            var now = DateTime.UtcNow;
            Win32Window.Pump();
            while (_cmds.TryDequeue(out var cmd)) cmd();
            if (_dups.Count < _cfg.Screens.Count && t - lastSync >= 2) _applyPending = true;   // 有屏抓屏没建起来：每 2 秒再试，别一直黑着
            if (_applyPending) { _applyPending = false; SyncResources(); lastSig = null; lastSync = t; }

            // 鼠标只能在这几块屏里（ClipCursor 会被 UAC/锁屏/其他程序重置，每 0.25 秒查一次）
            if ((now - lastClip).TotalSeconds >= 0.25)
            {
                lastClip = now;
                var want = _cfg.ClipRect;
                if (!GetClipCursor(out var cur) || !cur.Equals(want)) ClipCursor(&want);
            }
            _win!.Guard(now);
            Stats.TopmostRaised = _win.Raised;
            var main = _cfg.Screens[0];
            _blackout!.Show(_cfg.LaptopOff, main.Rect);
            _blackout.Enforce(now);

            // ---- 转头 → 视窗 ----
            var st = _head.Get();
            bool imuOk = st.Connected && st.Ready && st.LastPacketAge < 3 && HeadMath.ValidAngle(st.Yaw);
            if (imuOk)
            {
                double y = _filter.Step(st.Yaw, dt);
                if (!_imuWasOk || _mapper.Yaw0 is null) _mapper.Recenter(y, _canvas.X(0));   // 转头数据（重新）连上 → 自动回中
                if (now < _calibUntil) _mapper.Recenter(y, _canvas.X(0));
                double drift = _drift.Step(y, t);
                if (drift != 0) _mapper.Shift(drift);
            }
            else _drift.Reset();
            _imuWasOk = imuOk;
            int vx = _cfg.HeadFixed ? (int)_canvas.X(0)
                   : imuOk && _filter.X is double yf ? _mapper.Update(yf) : _mapper.XInt;
            if (t - lastHeadLog >= 2)
            {
                lastHeadLog = t;
                Log.Write($"[转头] yaw={st.Yaw:F2} 滤波={_filter.X:F2} 基准={_mapper.Yaw0:F2} 视窗x={vx} 已消漂移={_drift.Absorbed:F1}° 帧率={Stats.Fps} 包/秒={st.Rate:F0} 格式={st.Format}");
            }

            // ---- 抓屏：只抓看得见的屏 ----
            bool uploaded = false;
            foreach (var (pos, dup) in _dups)
            {
                double sx = _canvas.X(pos);
                bool visible = sx < vx + ScreenModel.ScreenW + _canvas.Gap / 2 && sx + ScreenModel.ScreenW > vx - _canvas.Gap / 2;
                dup.SetActive(visible);
                if (visible && dup.Poll()) uploaded = true;
            }

            // ---- 提示文字 ----
            string? msg = now < _calibUntil ? "看正前方，保持不动…"
                        : !_cfg.HeadFixed && !imuOk && st.Connected && st.Frames > 0 && st.LastPacketAge >= 3 ? "没收到转头数据，画面停在原地。请把眼镜线拔下来，再插上"
                        : !_cfg.HeadFixed && !st.Connected ? "没收到转头数据，画面停在原地。请把眼镜线拔下来，再插上"
                        : !_cfg.HeadFixed && st.Connected && !HeadMath.ValidAngle(st.Yaw) ? "眼镜姿态异常：请把眼镜平放静止，拔下后重新插入"
                        : !_cfg.HeadFixed && st.Connected && !st.Ready ? "正在校准转头传感器，请保持头部静止…"
                        : null;
            string? toast = now < _toastUntil ? _toast : null;

            // ---- 按需重画：什么都没变就不画也不交换（Windows 也不用为眼镜屏合成），最多 0.5 秒兜底重画一次 ----
            var cursor = cursors.Get();
            var sig = (vx, cursor?.x, cursor?.y, cursor?.handle, msg, toast, _dups.Count);
            if (!uploaded && Equals(sig, lastSig) && t - lastDraw < 0.5)
            {
                Thread.Sleep(3);
                continue;
            }

            // ---- 画 ----
            var g = _cfg.Glasses;
            _gpu!.Begin(_rtv!, g.W, g.H);
            float k = g.H / (float)ScreenModel.ScreenH;          // 眼镜像素 / 桌面像素（1080/1080 = 1）
            bool linear = Math.Abs(k - 1) > 1e-6;
            float oy = (g.H - ScreenModel.ScreenH * k) / 2;
            foreach (var (pos, dup) in _dups)
            {
                if (!dup.HasFrame) continue;
                var fit = ScreenModel.FitSlot(dup.W, dup.H);
                float x = (float)(_canvas.X(pos) - vx + fit.X) * k;
                if (x < g.W && x + fit.W * k > 0)
                    _gpu.Quad(dup.Srv, x, oy + fit.Y * k, fit.W * k, fit.H * k, Blend.Opaque, linear || fit.Scale != 1f);
            }
            if (cursor is { } c)
                foreach (var (pos, s) in _cfg.Screens)
                    if (s.Contains(c.x, c.y))
                    {
                        var fit = ScreenModel.FitSlot(s.W, s.H);
                        float px = (float)(_canvas.X(pos) - vx + fit.X + (c.x - s.X) * fit.Scale - c.shape.HotX) * k;
                        float py = oy + (fit.Y + (c.y - s.Y) * fit.Scale - c.shape.HotY) * k;
                        DrawCursor(c.handle, c.shape, px, py, k);
                    }
            if (msg != null) { _msgTex!.Set(msg); _msgTex.Draw((g.W - _msgTex.W) / 2f, g.H - _msgTex.H - 60); }
            if (toast != null) { _toastTex!.Set(toast); _toastTex.Draw((g.W - _toastTex.W) / 2f, 60); }

            var hr = _swap!.Present(_cfg.VSync ? 1u : 0u, PresentFlags.None);
            if (hr.Failure) Log.Write($"[渲染] Present 失败 0x{hr.Code:X8}");
            lastSig = sig;
            lastDraw = t;
            if (!_cfg.VSync)                                     // 不等垂直同步时自己限到约 60 帧，免得空转吃核显
            {
                double rest = 1 / 60.0 - (sw.Elapsed.TotalSeconds - t);
                if (rest > 0.001) Thread.Sleep(TimeSpan.FromSeconds(rest));
            }
        }
    }

    /// <summary>自绘鼠标指针（桌面复制的画面里不含指针）。纹理按 HCURSOR 缓存，一次会话内只建一次。
    /// 【交接 KI-09】缓存只在会话结束时释放；系统指针就十几种，正常不会涨，但动画指针/自定义指针多的程序可能让它慢慢变大</summary>
    void DrawCursor(IntPtr handle, CursorShape shape, float x, float y, float k)
    {
        if (!_cursorTex.TryGetValue(handle, out var ct))
        {
            var (t1, s1) = _gpu!.CreateTexture(shape.W, shape.H, shape.Bgra);
            ID3D11Texture2D? t2 = null;
            ID3D11ShaderResourceView? s2 = null;
            if (shape.InvertMask != null) (t2, s2) = _gpu.CreateTexture(shape.W, shape.H, shape.InvertMask);
            ct = (s1, s2, new IDisposable[] { t1, s1, t2!, s2! }.Where(d => d != null).ToArray());
            _cursorTex[handle] = ct;
        }
        _gpu!.Quad(ct.rgba, x, y, shape.W * k, shape.H * k, Blend.Premultiplied);
        if (ct.inv != null) _gpu.InvertMask(ct.inv, x, y, shape.W * k, shape.H * k);
    }

    void Cleanup()
    {
        foreach (var d in _dups.Values) d.Dispose();
        _dups.Clear();
        foreach (var c in _cursorTex.Values) foreach (var d in c.keep) d.Dispose();
        _msgTex?.Dispose();
        _toastTex?.Dispose();
        _rtv?.Dispose();
        _swap?.Dispose();
        _blackout?.Dispose();
        _win?.Dispose();
        _gpu?.Dispose();
        _factory?.Dispose();
    }
}
