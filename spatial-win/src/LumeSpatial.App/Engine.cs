// 主控：按设置开/关扩展屏、运行中增减屏、拔插眼镜恢复。所有显示设置改动都在本类自己的线程上串行执行，
// 界面线程只发命令、读状态（StateChanged 事件）。流程对应 Mac 正式版 Engine.swift 的 reconcile / bringUp / teardown。
//
// 线程模型：
//   "LumeSpatial 主控" 线程  —— 消费 _queue 里的命令，所有 DisplayTopology / Vdd / WindowMover 调用只在这里发生（会阻塞几秒，绝不能放界面线程）
//   计时器（线程池） —— 每秒 Post(Poll) 一次巡检
//   "LumeSpatial 渲染" 线程  —— RenderSession 自己的，见 Render\RenderSession.cs
//   "LumeSpatial IMU" 线程   —— ImuReader 自己的
// 状态机（每秒 Reconcile 一次，"想要"和"现状"对齐）：
//   没眼镜 → 若在运行，3 秒后 TearDown │ 有眼镜 + 已引导 + 扩展屏开 + 测试版没在跑 → BringUp │ 运行中布局被系统改了 → Relayout
// 状态改动一律走 Publish()，事件在主控线程上触发；界面侧（Controller）负责切回 WPF 线程。
using LumeSpatial.App.Render;
using LumeSpatial.Core;

namespace LumeSpatial.App;

// Unsupported：插的是别家眼镜（按显示器 EDID 名称关键词判断，见 DisplayTopology.FindUnsupportedGlasses；v1.0.6 修 KI-04）
public enum GlassesState { None, Connected, Unsupported }

/// <summary>给界面看的状态快照</summary>
public sealed record EngineState
{
    public GlassesState Glasses { get; init; }
    public string GlassesName { get; init; } = "";
    public bool Running { get; init; }            // 扩展屏已开、眼镜在显示
    public bool Busy { get; init; }               // 正在开/关/换布局
    public string BusyText { get; init; } = "";
    public bool ImuOk { get; init; }
    public bool Frozen { get; init; }             // 转头数据断了
    public bool Lagging { get; init; }            // 连续 5 秒低于 45 帧
    public int Fps { get; init; } = 60;
    public string Error { get; init; } = "";      // 开启失败的原因（用户能看懂）
    public bool DriverMissing { get; init; }
    public bool OtherInstanceRunning { get; init; }   // 测试版 LumeSpatial 正在运行（两个不能同时用）
}

public sealed class Engine
{
    public readonly Settings Settings;
    public readonly ImuReader Imu;
    public event Action<EngineState>? StateChanged;
    public EngineState State { get; private set; } = new();

    readonly SerialQueue _queue;
    RenderSession? _session;
    LayoutPlan? _plan;
    DateTime? _lostSince;
    readonly RelayoutLimiter _relayouts = new();
    int _slowSecs;
    bool _ext;                                    // 扩展屏开关（本次运行）
    bool _backupMine;                             // 显示备份是本次开启时拍的
    string _lastError = "";

    /// <param name="passive">只读模式（界面截图用）：不巡检、不动任何显示设置</param>
    public Engine(Settings settings, bool passive = false)
    {
        Settings = settings;
        Imu = new ImuReader(start: !passive);
        _ext = settings.AutoExt;
        _queue = new SerialQueue("LumeSpatial 主控", Safe);
        _timer = new Timer(_ => { if (!passive) Post(Poll); }, null, 500, 1000);
    }

    // 每秒巡检。退出时 Shutdown 先停它
    readonly Timer _timer;

    /// <summary>界面截图用：直接设一个状态</summary>
    public void FakeState(EngineState s, bool ext = true) { _ext = ext; State = s; }

    static void Safe(Action a)
    {
        try { a(); }
        catch (Exception e) { Log.Write("[主控] 出错: " + e); }
    }

    void Post(Action a) => _queue.Post(a);

    void Publish(Func<EngineState, EngineState> f)
    {
        State = f(State);
        StateChanged?.Invoke(State);
    }

    public bool ExtOn => _ext;
    public RenderSession? Session => _session;

    // ---------------- 界面调用（任意线程） ----------------
    public void SetExt(bool on) => Post(() => { _ext = on; Reconcile(); });
    public void ApplySettings() => Post(() => { if (_session != null) Relayout(); });
    public void Recenter() => Post(() => { _session?.Recenter(); _session?.Toast("已回到正前方"); });
    public void Calibrate() => Post(() => { _session?.Calibrate(); Log.Write("[主控] 重新校准"); });
    public void Toast(string s, double seconds = 1.8) => Post(() => _session?.Toast(s, seconds));
    public void Kick() => Post(Reconcile);

    /// <summary>退出：关扩展屏、恢复显示，然后回调（在主控线程上完成）。
    /// 一调用就不再接受新命令，排在后面的巡检也不会执行，否则恢复显示后又会把扩展屏打开（v1.0.7 修 KI-14）。
    /// 恢复出错也要回调，否则托盘图标没了、进程却不退出</summary>
    public void Shutdown(Action done)
    {
        _timer.Dispose();
        _queue.Close(() =>
        {
            try { TearDown("退出"); Imu.Stop(); }
            finally { done(); }
        });
    }

    // ---------------- 主控线程 ----------------
    /// <summary>每秒巡检：算"转头断了 / 画面卡"两个提示状态，然后 Reconcile。
    /// 卡顿 = 渲染统计连续 5 秒低于 45 帧（产品定义第七节），只在多屏时提示（1 块屏减不了）。</summary>
    void Poll()
    {
        var st = Imu.Get();
        var s = _session?.Stats;
        bool frozen = _session != null && !(Settings.Count == 1 && Settings.Fix1 == Fix1.Head)
                      && (!st.Connected || (st.Frames > 0 && st.LastPacketAge > 3));
        if (s != null)
        {
            _slowSecs = s.Fps < 45 ? _slowSecs + 1 : 0;
            if (_slowSecs == 5) Log.Write($"[主控] 画面变卡：{s.Fps} 帧（{s.Captures}）");
        }
        else _slowSecs = 0;
        bool lag = _slowSecs >= 5 && Settings.Count > 1;
        if (frozen != State.Frozen || lag != State.Lagging || st.Connected != State.ImuOk || (s != null && s.Fps != State.Fps))
            Publish(x => x with { Frozen = frozen, Lagging = lag, ImuOk = st.Connected, Fps = s?.Fps ?? 60 });
        Reconcile();
    }

    /// <summary>测试版 LumeSpatial Legacy（Python，V0.3.x）是否在运行：按窗口标题识别。两者共用同一个虚拟显示驱动和计划任务，同时跑会互相改布局</summary>
    static bool OtherInstanceRunning()
    {
        bool found = false;
        Native.EnumWindows((h, _) =>
        {
            if (Native.IsWindowVisible(h) || Native.ClassName(h) == "LumeSpatialBlackout")
            {
                var t = Native.WindowText(h);
                if (t.StartsWith("LumeSpatial Legacy")) { found = true; return false; }
            }
            return true;
        }, IntPtr.Zero);
        return found;
    }

    /// <summary>把"想要的状态"（设置 + 眼镜在不在）和"现状"（_session 有没有、布局对不对）对齐。可以反复调用，没变化时什么都不做</summary>
    void Reconcile()
    {
        if (_queue.Closing) return;                            // 正在退出：只等收尾，不再打开任何东西
        var ds = DisplayTopology.Enumerate();
        var g = DisplayTopology.FindGlasses(ds);
        if (g == null)
        {
            var foreign = DisplayTopology.FindUnsupportedGlasses(ds);
            if (foreign != null)
            {
                if (State.Glasses != GlassesState.Unsupported || State.GlassesName != foreign)
                {
                    Log.Write($"[主控] 插了不支持的眼镜：{foreign}");
                    Publish(x => x with { Glasses = GlassesState.Unsupported, GlassesName = foreign });
                }
            }
            else if (State.Glasses != GlassesState.None) { Log.Write("[主控] 眼镜屏断开"); Publish(x => x with { Glasses = GlassesState.None, GlassesName = "" }); }
            if (_session != null)
            {
                // 拔掉眼镜 3 秒内没插回 → 副屏关闭，窗口回到电脑屏幕（USB-C 偶发枚举抖动不算）
                _lostSince ??= DateTime.UtcNow;
                if ((DateTime.UtcNow - _lostSince.Value).TotalSeconds > 3) TearDown("眼镜 3 秒没接回");
            }
            return;
        }
        _lostSince = null;
        if (State.Glasses != GlassesState.Connected)
        {
            string name = GlassesProfile.Current.DisplayName(g.HwId);
            Log.Write($"[主控] 找到眼镜：{name}（{g.Name}）");
            _lastError = "";                                   // 重新插上眼镜 = 再试一次
            Publish(x => x with { Glasses = GlassesState.Connected, GlassesName = name, Error = "" });
        }
        bool other = OtherInstanceRunning();
        if (other != State.OtherInstanceRunning) Publish(x => x with { OtherInstanceRunning = other });
        bool want = Settings.Onboarded && _ext && !other;
        if (want && _session == null) BringUp();
        else if (!want && _session != null) TearDown(other ? "测试版 LumeSpatial 在运行" : "扩展屏关闭");
        else if (_session != null && _plan != null && !DisplayTopology.LayoutMatches(ds, _plan))
        {
            if (_relayouts.GaveUp) return;
            if (!_relayouts.Allow(DateTime.UtcNow))           // 修不好就停，免得和系统来回打架、屏幕一直闪
            {
                if (_relayouts.GaveUp) Log.Write("[主控] 布局多次修正无效，不再自动修正：" + DisplayTopology.Describe(ds));
                return;
            }
            Log.Write("[主控] 布局被改变，重新排布");
            Relayout();
        }
    }

    int[] Positions => ScreenModel.Positions(Math.Clamp(Settings.Count, 1, 3), Settings.Side);

    SessionConfig MakeConfig(LayoutPlan plan)
    {
        var ds = DisplayTopology.Enumerate().ToDictionary(d => d.Name);
        return new SessionConfig(
            plan.ScreenByPos.ToDictionary(kv => kv.Key, kv => ds[kv.Value]),
            ds[plan.Glasses],
            Settings.Count == 1 && Settings.Fix1 == Fix1.Head,
            ScreenModel.DefaultGain * Settings.GainScale, Settings.DeadzoneDeg, Settings.FilterMinCutoff, Settings.FilterBeta,
            Settings.VSync, Settings.Laptop == LaptopMode.Off, Settings.EdgeMarginPx, Settings.DriftDegPerSec, Settings.GapPx);
    }

    void Busy(string text) => Publish(x => x with { Busy = true, BusyText = text });

    /// <summary>开扩展屏，顺序不能乱：眼镜切"扩展" → 备份显示设置 → 开虚拟屏 → 对齐虚拟屏数量 → 应用布局 → 搬走眼镜屏上的窗口 → 起渲染。
    /// 任一步失败：TearDown 恢复原样，Error 里放用户能看懂的原因，等用户点"再试一次"（不自动反复重试，免得屏幕一直闪）</summary>
    void BringUp()
    {
        if (_lastError != "" && State.Error != "") return;    // 上次失败了：等用户点"重试"（Kick 会清掉）
        Log.Write($"[主控] 开启扩展屏：{Settings.Count} 块 {string.Join(",", Positions)}");
        _relayouts.Reset();
        Busy("正在开启扩展屏…");
        try
        {
            if (!DisplayTopology.EnsureGlassesExtended()) throw new SpatialException("眼镜没能切换到“扩展”模式，请按 Win+P 选“扩展”");
            // 虚拟屏一出现 Windows 就套用记住的组合布局 → 备份必须在开虚拟屏之前拍（测试版 2026-10-14 踩过）
            if (!DisplayTopology.HasBackup) { DisplayTopology.SaveBackup(); _backupMine = true; }
            if (Vdd.PowerTasksAvailable() && !Vdd.On()) throw new SpatialException("虚拟屏没能开启，请稍等几秒再试");
            if (Vdd.Count() == 0 && !Vdd.DriverInstalled())
            {
                Publish(x => x with { DriverMissing = true });
                throw new SpatialException("没有装 LumeSpatial 显示驱动");
            }
            if (!Vdd.EnsureCount(Vdd.WantCount, Busy)) Log.Write("[主控] 虚拟屏数量没对齐，按现有的用");
            var glassesBefore = DisplayTopology.FindGlasses(DisplayTopology.Enumerate());
            var snap = glassesBefore is { Attached: true } ? WindowMover.Snapshot(glassesBefore) : new();
            _plan = DisplayTopology.Apply(Positions, Settings.ScalePercent);
            Thread.Sleep(500);                                 // 等桌面重排稳定后再开抓屏
            var ds = DisplayTopology.Enumerate();
            var main = ds.First(d => d.Name == _plan.ScreenByPos[0]);
            // 眼镜屏上原来的窗口会被眼镜画面盖住、鼠标也到不了 → 搬到主屏
            if (glassesBefore != null && snap.Count > 0) WindowMover.MoveSnapshot(snap, glassesBefore.W, glassesBefore.H, main);
            var g = ds.First(d => d.Name == _plan.Glasses);
            WindowMover.Move(g, main);
            _session = new RenderSession(MakeConfig(_plan), Imu);
            _session.Failed += msg => Post(() => { _lastError = msg; TearDown("渲染失败"); Publish(x => x with { Error = "眼镜画面没能显示：" + msg }); });
            _session.Toast($"LumeSpatial 已开启 · {Settings.Count} 块屏", 3);
            _lastError = "";
            Publish(x => x with { Running = true, Busy = false, Error = "", DriverMissing = false });
        }
        catch (Exception e)
        {
            Log.Write("[主控] 开启失败: " + e.Message);
            _lastError = e.Message;
            TearDown("开启失败", keepError: true);
            Publish(x => x with { Error = e is SpatialException ? e.Message : "开启失败：" + e.Message });
        }
    }

    /// <summary>运行中换布局：加减屏 / 换副屏位置 / 电脑屏幕开关 / 1 块屏固定方式</summary>
    void Relayout()
    {
        if (_session == null || _plan == null) return;
        var oldPlan = _plan;
        var ds = DisplayTopology.Enumerate();
        // 被去掉的屏上的窗口搬到主屏（产品定义 5.3：不能丢）
        var main = ds.First(d => d.Name == oldPlan.ScreenByPos[0]);
        var keep = Positions.Where(p => p != 0).ToHashSet();
        var removed = oldPlan.ScreenByPos.Where(kv => kv.Key != 0 && !keep.Contains(kv.Key))
                                         .Select(kv => ds.FirstOrDefault(d => d.Name == kv.Value && d.Attached)).Where(d => d != null).ToList();
        foreach (var r in removed) WindowMover.Move(r!, main);
        Busy("正在调整屏幕…");
        try
        {
            _plan = DisplayTopology.Apply(Positions, Settings.ScalePercent);
            _session.Reconfigure(MakeConfig(_plan));
        }
        catch (Exception e) { Log.Write("[主控] 换布局失败: " + e.Message); }
        Publish(x => x with { Busy = false });
    }

    /// <summary>关扩展屏并把电脑恢复原样：停渲染 → 放开鼠标 → 副屏窗口搬回主屏 → 按备份恢复 → 关虚拟屏 → 复核 → 兜底确保电脑屏亮着。
    /// 什么都没开过时直接返回。崩溃时同样的恢复由守护进程做（SystemInfo.RunGuard）</summary>
    void TearDown(string why, bool keepError = false)
    {
        if (_session == null && !_backupMine && !DisplayTopology.HasBackup)
        {
            if (State.Busy || State.Running) Publish(x => x with { Busy = false, Running = false });
            return;
        }
        Log.Write($"[主控] 关闭扩展屏（{why}）");
        Busy("正在关闭扩展屏…");
        var plan = _plan;
        _session?.Stop();
        _session = null;
        _plan = null;
        unsafe { Native.ClipCursor(null); }
        try
        {
            // 副屏上的窗口搬回电脑屏幕（虚拟屏断开后 Windows 也会挪，但位置乱）
            if (plan != null)
            {
                var ds = DisplayTopology.Enumerate();
                var main = ds.FirstOrDefault(d => d.Name == plan.ScreenByPos[0]);
                if (main != null)
                    foreach (var v in plan.ScreenByPos.Where(kv => kv.Key != 0))
                        if (ds.FirstOrDefault(d => d.Name == v.Value && d.Attached) is { } src) WindowMover.Move(src, main);
            }
            if (DisplayTopology.HasBackup) DisplayTopology.Restore();
            if (Vdd.PowerTasksAvailable()) Vdd.Off();
            Thread.Sleep(1000);                                // 虚拟屏消失后 Windows 会重排一次，等它稳定再复核
            DisplayTopology.VerifyRestored();
            DisplayTopology.EnsurePcScreen();
        }
        catch (Exception e) { Log.Write("[主控] 恢复显示出错: " + e.Message); }
        _backupMine = false;
        Publish(x => x with { Running = false, Busy = false, Frozen = false, Lagging = false, Error = keepError ? x.Error : "" });
    }

    /// <summary>"重试"：清掉上次的失败，再来一次</summary>
    public void Retry() => Post(() => { _lastError = ""; Publish(x => x with { Error = "" }); Reconcile(); });
}
