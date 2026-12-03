// 界面层的总调度：面板、引导、托盘、快捷键都通过它改设置、发命令给 Engine。全部在 WPF 界面线程上调用。
// 分工：Controller 改 Settings 并保存 → 调 Engine.ApplySettings()/SetExt() 让主控线程去改显示；面板只订阅 Changed 重画，不直接碰 Engine 内部。
using System.Windows;
using LumeSpatial.App.UI;
using LumeSpatial.Core;

namespace LumeSpatial.App;

public sealed class Controller
{
    public static readonly string Version = typeof(Controller).Assembly.GetName().Version!.ToString(3);   // 来自 csproj <Version>，只改那一处
    public readonly Settings S;
    public readonly Engine Engine;
    public readonly int Recommended;
    public readonly string PcKind;
    public EngineState State => Engine.State;
    public event Action? Changed;                  // 设置或状态变了 → 面板重画
    public bool LagDismissed;
    public string? UpdateNotice;                   // 有新版本时的一句话（null = 没有）

    Tray? _tray;
    PanelWindow? _panel;
    OnboardingWindow? _onboarding;
    bool _wasLagging;
    DateTime _lagNoticeAt = DateTime.MinValue;     // 卡顿提醒最多 5 分钟一次，免得帧率上下跳时反复弹

    public Controller(bool passive = false)
    {
        S = passive ? new Settings() : Settings.Load();
        (Recommended, PcKind) = SystemInfo.RecommendedScreens();
        if (S.Count == 0) S.Count = Recommended;
        Engine = new Engine(S, passive);
        Engine.StateChanged += st => Application.Current.Dispatcher.BeginInvoke(() =>
        {
            if (st.Lagging && !_wasLagging && DateTime.UtcNow - _lagNoticeAt > TimeSpan.FromMinutes(5)) LagNotice(st.Fps);
            _wasLagging = st.Lagging;
            if (!st.Lagging) LagDismissed = false;
            _tray?.SetAlert(NeedsAttention);
            Changed?.Invoke();
        });
    }

    public void Start()
    {
        _tray = new Tray(this);
        _panel = new PanelWindow(this);
        Hotkeys.Start(OnHotkey);
        if (!S.Onboarded) ShowOnboarding();
        StartAutoUpdateCheck();
        Log.Write($"LumeSpatial {Version} 启动 · {Environment.OSVersion} · {PcKind} · 推荐 {Recommended} 块 · 屏数 {S.Count}");
    }

    public bool NeedsAttention => State.Glasses == GlassesState.Connected &&
        (State.Frozen || (State.Lagging && !LagDismissed) || State.Error != "" || UpdateNotice != null);

    public void TogglePanel()
    {
        if (!S.Onboarded) { ShowOnboarding(); return; }
        _panel!.Toggle();
    }

    public void ShowOnboarding()
    {
        if (_onboarding is { IsLoaded: true }) { _onboarding.Activate(); return; }
        _onboarding = new OnboardingWindow(this);
        _onboarding.Show();
        _onboarding.Activate();
    }

    void Save() { S.Save(); Changed?.Invoke(); }

    // ---------------- 面板操作（点了马上生效） ----------------
    public void SetCount(int n)
    {
        var (c, side) = ScreenModel.ChangeCount(S.Count, S.Side, n);
        if (c == S.Count) { if (n > 3) PanelToast("最多 3 块"); return; }
        bool more = c > S.Count;
        (S.Count, S.Side) = (c, side);
        LagDismissed = false;
        _lagNoticeAt = DateTime.MinValue;          // 换了屏数：之后真卡了要重新提醒
        Save();
        Engine.ApplySettings();
        string msg = c == 1 ? "现在是 1 块屏" : c == 2 ? $"现在是 2 块屏（副屏在{(S.Side == Side.Right ? "右" : "左")}边）" : "现在是 3 块屏（左右各一块副屏）";
        // 超过推荐屏数：提醒但不拦（用户要求 2026-10-26）；眼镜里一条 + 电脑右下角通知一条（戴着眼镜看不到面板）
        if (more && c > Recommended)
        {
            Log.Write($"[界面] 屏数 {c} 超过推荐 {Recommended}，已提醒");
            Engine.Toast($"{msg}。这台电脑推荐 {Recommended} 块，{c} 块可能会明显卡顿", 5);
            _tray?.Balloon("电脑性能可能不够", $"这台电脑推荐 {Recommended} 块屏，现在是 {c} 块，画面可能会明显卡顿。觉得卡可以减少一块屏（Ctrl+Alt+−）。");
        }
        else Engine.Toast(msg);
    }

    void LagNotice(int fps)
    {
        _lagNoticeAt = DateTime.UtcNow;
        Log.Write($"[界面] 卡顿提醒：{fps} 帧，{S.Count} 块屏");
        Engine.Toast($"电脑性能不够，画面明显卡顿（每秒 {fps} 帧）。减少一块屏会流畅很多：Ctrl+Alt+−", 6);
        _tray?.Balloon("电脑性能不够，画面卡顿", $"现在每秒 {fps} 帧（流畅是 60）。减少一块屏会流畅很多：按 Ctrl+Alt+−，或在 LumeSpatial 面板里点 −。");
    }

    public void SetSide(Side s)
    {
        if (s == S.Side) return;
        S.Side = s;
        Save();
        if (S.Count == 2) { Engine.ApplySettings(); Engine.Toast($"副屏放到{(s == Side.Right ? "右" : "左")}边了"); }
    }

    public void SetFix1(Fix1 f)
    {
        if (f == S.Fix1) return;
        S.Fix1 = f;
        Save();
        Engine.ApplySettings();
        if (f == Fix1.Space) Engine.Recenter();
        Engine.Toast(f == Fix1.Head ? "画面固定在眼前" : "画面固定在空中");
    }

    public void SetExt(bool on)
    {
        Engine.SetExt(on);
        Changed?.Invoke();
    }

    public void SetLaptop(LaptopMode m) { S.Laptop = m; Save(); Engine.ApplySettings(); }
    public void SetAutoExt(bool on) { S.AutoExt = on; Save(); }

    public void SetAutoStart(bool on)
    {
        S.AutoStart = on;
        SystemInfo.SetAutoStart(on);
        Save();
    }

    public void Recenter() => Engine.Recenter();
    public void Calibrate() { Engine.Calibrate(); Engine.Toast("看正前方，保持不动…"); }

    public void ExportLog()
    {
        var path = SystemInfo.ExportLogs(Version);
        PanelToast(path != null ? $"已保存到 桌面\\{System.IO.Path.GetFileName(path)}" : "导出失败");
    }

    // ---------------- 更新（v1.0.6：自动检查 + 一键更新，见 SystemInfo 自动更新一节） ----------------
    SystemInfo.UpdateInfo? _update;
    bool _updating;
    System.Windows.Threading.DispatcherTimer? _updateTimer;

    /// <summary>启动 1 分钟后查一次，之后每 24 小时一次；地址为空（官网未定）时不查</summary>
    void StartAutoUpdateCheck()
    {
        if (string.IsNullOrWhiteSpace(S.UpdateUrl)) return;
        _updateTimer = new System.Windows.Threading.DispatcherTimer { Interval = TimeSpan.FromMinutes(1) };
        _updateTimer.Tick += async (_, _) =>
        {
            _updateTimer.Interval = TimeSpan.FromHours(24);
            if (_update != null || _updating) return;
            var r = await SystemInfo.CheckUpdate(S.UpdateUrl, Version);
            if (r.info == null) return;
            SetUpdate(r.info);
            _tray?.Balloon($"LumeSpatial {r.info.Version} 已发布", "点任务栏右下角的 LumeSpatial 图标更新");
        };
        _updateTimer.Start();
    }

    void SetUpdate(SystemInfo.UpdateInfo? u)
    {
        _update = u;
        UpdateNotice = u == null ? null : $"LumeSpatial {u.Version} 已发布：{u.Notes}";
        _tray?.SetAlert(NeedsAttention);
        Changed?.Invoke();
    }

    /// <summary>"稍后"：收起提示；下一次 24 小时检查还会再提醒</summary>
    public void LaterUpdate() => SetUpdate(null);

    public async void CheckUpdate()
    {
        var r = await SystemInfo.CheckUpdate(S.UpdateUrl, Version);
        SetUpdate(r.info);
        PanelToast(r.message);
    }

    /// <summary>"立即更新"：有安装包直链 + SHA-256 就一键更新（下载 → 校验 → 退出恢复显示 → 静默安装），否则打开下载页</summary>
    public async void InstallUpdate()
    {
        var u = _update;
        if (u == null || _updating) return;
        if (!u.OneClick) { SystemInfo.OpenPage(u.Page); return; }
        _updating = true;
        PanelToast("正在下载新版本…");
        var file = await SystemInfo.DownloadUpdate(u);
        _updating = false;
        if (file == null)
        {
            PanelToast("下载失败，已打开下载页");
            SystemInfo.OpenPage(u.Page);
            return;
        }
        // 先正常退出（关扩展屏、恢复显示），再启动安装包；安装包自己的 taskkill 只是兜底
        Quit(() => SystemInfo.RunInstaller(file));
    }

    public void PanelToast(string s) => _panel?.ShowToast(s);

    public void ShowHelp()
    {
        _panel?.Hide();
        new MessageWindow("LumeSpatial 使用帮助",
            "插上眼镜后，眼镜里会多出几块屏：正前方是主屏（和电脑屏幕一样），转头看左右的副屏。窗口可以直接拖到副屏上。\n\n" +
            "· 画面偏了：按 Ctrl+Alt+R 回到正前方\n· 加一块屏 / 减一块屏：Ctrl+Alt+= / Ctrl+Alt+−\n· 临时关掉扩展屏：Ctrl+Alt+L\n" +
            "· 拔掉眼镜 3 秒，副屏自动关闭，窗口回到电脑屏幕\n\n眼镜插上时请平放、别晃，等眼镜亮屏。转头没反应时把眼镜线拔下来再插上。",
            new[] { ("知道了", true) }).ShowDialog();
    }

    public void AskQuit()
    {
        _panel?.Hide();
        var r = new MessageWindow("退出 LumeSpatial？", "眼镜里的副屏会关闭，上面的窗口会移回电脑屏幕。", new[] { ("取消", false), ("退出", true) }).ShowDialog();
        if (r == true) Quit();
    }

    /// <param name="after">显示恢复完、程序结束前要做的事（一键更新用来启动安装包）</param>
    public void Quit(Action? after = null)
    {
        Log.Write("[界面] 退出");
        _updateTimer?.Stop();
        Hotkeys.Stop();
        _tray?.Dispose();
        Engine.Shutdown(() => Application.Current.Dispatcher.BeginInvoke(() => { after?.Invoke(); Application.Current.Shutdown(); }));
    }

    public void FinishOnboarding(int count)
    {
        S.Count = Math.Clamp(count, 1, 3);
        S.Onboarded = true;
        Save();
        SystemInfo.SetAutoStart(S.AutoStart);
        Engine.SetExt(true);
        _tray?.Balloon($"LumeSpatial 已开启 · {S.Count} 块屏", "要调整屏幕，点任务栏右下角的 LumeSpatial 图标");
    }

    // ---------------- 快捷键：Ctrl+Alt+R 回正 / = 加屏 / − 减屏 / L 开关扩展屏 ----------------
    void OnHotkey(string k)
    {
        if (!S.Onboarded || State.Glasses != GlassesState.Connected) return;
        switch (k)
        {
            case "R" when State.Running && !(S.Count == 1 && S.Fix1 == Fix1.Head): Recenter(); break;
            case "=" when State.Running: if (S.Count >= 3) Engine.Toast("最多 3 块"); else SetCount(S.Count + 1); break;
            case "-" when State.Running: if (S.Count > 1) SetCount(S.Count - 1); break;
            case "L":
                bool on = !Engine.ExtOn;
                SetExt(on);
                if (on) Engine.Toast("扩展屏已开启");
                break;
        }
    }
}
