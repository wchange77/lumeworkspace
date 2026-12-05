// 托盘面板（产品定义 5.1）：点任务栏右下角图标弹出；点面板外面或按 Esc 收起，LumeSpatial 继续在后台工作。
// 面板上的操作点了马上生效，没有"确定"按钮；只有"退出 LumeSpatial"要确认一次。
using System.Windows;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Media;
using System.Windows.Media.Animation;
using System.Windows.Media.Effects;
using System.Windows.Threading;
using LumeSpatial.Core;
using static LumeSpatial.App.UI.Ui;

namespace LumeSpatial.App.UI;

public sealed class PanelWindow : Window
{
    readonly Controller _c;
    readonly Border _card;
    readonly Border _toast;
    readonly DispatcherTimer _toastTimer = new() { Interval = TimeSpan.FromSeconds(2.2) };
    bool _settings;
    DateTime _hiddenAt;

    public PanelWindow(Controller c)
    {
        _c = c;
        Title = "LumeSpatial";
        WindowStyle = WindowStyle.None;
        AllowsTransparency = true;
        Background = Brushes.Transparent;
        ResizeMode = ResizeMode.NoResize;
        ShowInTaskbar = false;
        Topmost = true;
        Width = 344 + 40;
        SizeToContent = SizeToContent.Height;
        FontFamily = Font;
        _card = new Border
        {
            Width = 344, Margin = new Thickness(20), CornerRadius = new CornerRadius(16), Background = B("#f5ffffff"),
            BorderBrush = B("#26101317"), BorderThickness = new Thickness(0.5),
            Effect = new DropShadowEffect { BlurRadius = 30, ShadowDepth = 8, Direction = 270, Opacity = 0.3 },
        };
        _toast = new Border
        {
            Background = Fg, CornerRadius = new CornerRadius(8), Padding = new Thickness(12, 6, 12, 6), HorizontalAlignment = HorizontalAlignment.Center,
            VerticalAlignment = VerticalAlignment.Bottom, Margin = new Thickness(0, 0, 0, 78), Opacity = 0, IsHitTestVisible = false,
        };
        var root = new Grid();
        root.Children.Add(_card);
        root.Children.Add(_toast);
        Content = root;
        _toastTimer.Tick += (_, _) => { _toastTimer.Stop(); _toast.BeginAnimation(OpacityProperty, new DoubleAnimation(0, TimeSpan.FromMilliseconds(200))); };
        Deactivated += (_, _) => HidePanel();
        KeyDown += (_, e) => { if (e.Key == Key.Escape) HidePanel(); };
        c.Changed += () => { if (IsVisible) Render(); };
        SizeChanged += (_, _) => Place();
    }

    void HidePanel()
    {
        if (!IsVisible) return;
        Hide();
        _hiddenAt = DateTime.UtcNow;
    }

    public void Toggle()
    {
        if (IsVisible) { HidePanel(); return; }
        if ((DateTime.UtcNow - _hiddenAt).TotalMilliseconds < 300) return;    // 点托盘图标时面板先失焦收起，别马上又弹出来
        _settings = false;
        Render();
        Show();
        Place();
        Activate();
    }

    /// <summary>贴在主屏工作区右下角（任务栏上方）</summary>
    void Place()
    {
        var wa = System.Windows.Forms.Screen.PrimaryScreen!.WorkingArea;      // 物理像素
        double k = VisualTreeHelper.GetDpi(this).DpiScaleX;
        Left = wa.Right / k - ActualWidth + 10;
        Top = wa.Bottom / k - ActualHeight + 12;
    }

    public void ShowToast(string s)
    {
        _toast.Child = T(s, 12, Brushes.White);
        _toast.BeginAnimation(OpacityProperty, new DoubleAnimation(1, TimeSpan.FromMilliseconds(150)));
        _toastTimer.Stop();
        _toastTimer.Start();
    }

    /// <summary>界面截图（--snapshot）：不显示窗口，直接把面板画成 PNG</summary>
    public void RenderTo(string file, bool settings)
    {
        _settings = settings;
        Render();
        Snapshot.Save(_card, file);
    }

    // ---------------- 画面 ----------------
    void Render()
    {
        var st = _c.State;
        var root = new StackPanel();
        root.Children.Add(Header(st));
        root.Children.Add(_settings ? SettingsBody(st) : MainBody(st));
        if (!_settings) root.Children.Add(Footer());
        _card.Child = root;
    }

    FrameworkElement Header(EngineState st)
    {
        var g = new Grid { Margin = new Thickness(16, 14, 12, 12) };
        g.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        g.ColumnDefinitions.Add(new ColumnDefinition());
        g.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        if (_settings)
        {
            var back = IconButton("‹", () => { _settings = false; Render(); }, 20);
            g.Children.Add(back);
            var t = T("设置", 15, Fg, FontWeights.SemiBold);
            t.VerticalAlignment = VerticalAlignment.Center;
            t.Margin = new Thickness(8, 0, 0, 0);
            Grid.SetColumn(t, 1);
            g.Children.Add(t);
            return g;
        }
        var logo = new StackPanel { Orientation = Orientation.Horizontal };
        logo.Children.Add(LogoMark());
        var name = T("LumeSpatial", 15, Fg, FontWeights.Bold);
        name.Margin = new Thickness(7, 0, 0, 0);
        name.VerticalAlignment = VerticalAlignment.Center;
        logo.Children.Add(name);
        g.Children.Add(logo);
        var status = new StackPanel { Orientation = Orientation.Horizontal, HorizontalAlignment = HorizontalAlignment.Right, VerticalAlignment = VerticalAlignment.Center, Margin = new Thickness(0, 0, 6, 0) };
        bool on = st.Glasses == GlassesState.Connected;
        var dot = new Border { Width = 7, Height = 7, CornerRadius = new CornerRadius(4), Background = on ? Acc : Gray, Margin = new Thickness(0, 0, 6, 0), VerticalAlignment = VerticalAlignment.Center };
        if (on) dot.Effect = new DropShadowEffect { Color = Color.FromRgb(255, 90, 31), BlurRadius = 6, ShadowDepth = 0, Opacity = 0.35 };
        status.Children.Add(dot);
        status.Children.Add(T(on ? st.GlassesName : st.Glasses == GlassesState.Unsupported ? "不支持这副眼镜" : "未连接眼镜", 12, Fg2));
        Grid.SetColumn(status, 1);
        g.Children.Add(status);
        var gear = IconButton("⚙", () => { _settings = true; Render(); }, 15);
        Grid.SetColumn(gear, 2);
        g.Children.Add(gear);
        return g;
    }

    static FrameworkElement IconButton(string glyph, Action click, double size)
    {
        var t = T(glyph, size, Fg2, null, TextAlignment.Center);
        t.VerticalAlignment = VerticalAlignment.Center;
        var b = new Border { Width = 28, Height = 28, CornerRadius = new CornerRadius(8), Background = Brushes.Transparent, Child = t };
        return Clickable(b, click, Bg);
    }

    FrameworkElement MainBody(EngineState st)
    {
        var body = new StackPanel { Margin = new Thickness(16, 0, 16, 14) };
        if (st.Glasses == GlassesState.Unsupported)
        {
            // 产品定义第六节；"了解眼镜（打开官网）"按钮等官网地址定了再加
            body.Children.Add(Empty("这副眼镜暂时不支持", $"识别到的眼镜：{st.GlassesName}\nLumeSpatial 目前只支持：{LumeSpatial.Core.GlassesProfile.Current.SupportedText}。"));
            return body;
        }
        if (st.Glasses != GlassesState.Connected)
        {
            body.Children.Add(Empty("把眼镜插到电脑上", "用眼镜自带的 USB-C 线连接电脑，\n眼镜亮屏后这里会自动识别。"));
            return body;
        }
        // ---- 提示条（第六节：大白话说发生了什么 + 直接给解决动作）----
        if (st.OtherInstanceRunning)
            body.Children.Add(Banner("测试版 LumeSpatial 正在运行。两个不能同时用，请先退出测试版（Ctrl+Alt+X）。"));
        if (st.DriverMissing)
            body.Children.Add(Banner("没有装 LumeSpatial 显示驱动，眼镜里没法多出屏幕。请重新运行 LumeSpatial 安装程序。", new List<(string, bool, Action)> { ("再试一次", true, _c.Engine.Retry) }));
        else if (st.Error != "")
            body.Children.Add(Banner(st.Error, new List<(string, bool, Action)> { ("再试一次", true, _c.Engine.Retry) }));
        if (st.Frozen && st.Running)
            body.Children.Add(Banner("没收到转头数据，画面停在原地。请把眼镜线拔下来，再插上。", new List<(string, bool, Action)> { ("我已重插", true, () => _c.Engine.Kick()) }));
        if (st.Lagging && !_c.LagDismissed && _c.S.Count > 1 && st.Running)
            body.Children.Add(Banner($"画面有点卡（现在每秒 {st.Fps} 帧）。减少一块屏会流畅很多。", new List<(string, bool, Action)>
                { ($"减到 {_c.S.Count - 1} 块", true, () => _c.SetCount(_c.S.Count - 1)), ("先不用", false, () => { _c.LagDismissed = true; Render(); }) }));
        if (_c.UpdateNotice != null)
            body.Children.Add(Banner(_c.UpdateNotice, new List<(string, bool, Action)> { ("立即更新", true, _c.InstallUpdate), ("稍后", false, _c.LaterUpdate) }, info: true));
        if (st.Busy)
            body.Children.Add(Banner(st.BusyText, null, info: true));

        // ---- 扩展屏开关 ----
        bool ext = _c.Engine.ExtOn;
        body.Children.Add(Separated(Row(Stack(T("扩展屏", 13.5, Fg, FontWeights.SemiBold), T(ext ? "眼镜里是 LumeSpatial 生成的屏幕" : "眼镜里显示电脑原来的画面", 12, Fg2)),
                                        Switch(ext, _c.SetExt)), first: true));
        // ---- 屏幕数量 ----
        var s = _c.S;
        var pos = ScreenModel.Positions(s.Count, s.Side);
        bool over = s.Count > _c.Recommended;
        var sec = new StackPanel { Opacity = ext ? 1 : 0.4, IsEnabled = ext };
        sec.Children.Add(Row(Stack(T("屏幕数量", 13.5, Fg, FontWeights.SemiBold), T($"本机推荐 {_c.Recommended} 块", 12, Fg2)),
                             Stepper(s.Count, () => _c.SetCount(s.Count - 1), () => _c.SetCount(s.Count + 1), ext)));
        sec.Children.Add(LayoutMini(pos));
        string note = over ? $"这台电脑推荐 {_c.Recommended} 块，{s.Count} 块可能会卡"
                    : s.Count == 3 ? "左右各一块副屏，转头看" : s.Count == 2 ? "转头看副屏"
                    : s.Fix1 == Fix1.Head ? "和普通大屏一样，不用转头" : "转头时画面留在原处";
        var nt = T(note, 12, over ? Warn : Fg2, null, TextAlignment.Center);
        nt.Margin = new Thickness(0, 4, 0, 0);
        sec.Children.Add(nt);
        if (s.Count == 1)
        {
            var seg = Segmented(new List<(string, string?, bool, Action)>
            {
                ("固定在眼前", "画面跟着头走", s.Fix1 == Fix1.Head, () => _c.SetFix1(Fix1.Head)),
                ("固定在空中", "转头能看偏，像挂在墙上", s.Fix1 == Fix1.Space, () => _c.SetFix1(Fix1.Space)),
            }, ext);
            seg.Margin = new Thickness(0, 8, 0, 0);
            sec.Children.Add(seg);
        }
        else if (s.Count == 2)
        {
            var seg = Segmented(new List<(string, string?, bool, Action)>
            {
                ("左边", null, s.Side == Side.Left, () => _c.SetSide(Side.Left)),
                ("右边", null, s.Side == Side.Right, () => _c.SetSide(Side.Right)),
            }, ext);
            seg.Width = 150;
            var row = Row(T("副屏放在", 12, Fg2), seg);
            row.Margin = new Thickness(0, 8, 0, 0);
            ((FrameworkElement)row.Children[0]).VerticalAlignment = VerticalAlignment.Center;
            sec.Children.Add(row);
        }
        body.Children.Add(Separated(sec));
        // ---- 回到正前方 ----
        if (!(s.Count == 1 && s.Fix1 == Fix1.Head))
        {
            var btn = Button("回到正前方", _c.Recenter, false, ext && st.Running, 13.5, new Thickness(10), Kbd("Ctrl+Alt+R"));
            btn.HorizontalAlignment = HorizontalAlignment.Stretch;
            var sub = T("画面偏了就按一下，以你现在看的方向为正前方", 12, Fg2, null, TextAlignment.Center);
            sub.Margin = new Thickness(0, 6, 0, 0);
            body.Children.Add(Separated(Stack(btn, sub)));
        }
        return body;
    }

    static FrameworkElement Empty(string title, string text)
    {
        var sp = new StackPanel { Margin = new Thickness(8, 18, 8, 8) };
        var glasses = T("👓", 40, Gray, null, TextAlignment.Center);
        glasses.Margin = new Thickness(0, 0, 0, 8);
        sp.Children.Add(glasses);
        sp.Children.Add(T(title, 15, Fg, FontWeights.SemiBold, TextAlignment.Center));
        var p = T(text, 12.5, Fg2, null, TextAlignment.Center);
        p.Margin = new Thickness(0, 4, 0, 0);
        sp.Children.Add(p);
        var chips = new StackPanel { Orientation = Orientation.Horizontal, HorizontalAlignment = HorizontalAlignment.Center, Margin = new Thickness(0, 12, 0, 0) };
        foreach (var n in LumeSpatial.Core.GlassesProfile.Current.SupportedModels)
            chips.Children.Add(new Border { Background = Bg, CornerRadius = new CornerRadius(10), Padding = new Thickness(10, 3, 10, 3), Margin = new Thickness(3, 0, 3, 0), Child = T(n, 12) });
        sp.Children.Add(chips);
        return sp;
    }

    FrameworkElement Footer()
    {
        var g = new Grid { Margin = new Thickness(10) };
        var items = new (string, Action)[] { ("使用帮助", _c.ShowHelp), ("设置", () => { _settings = true; Render(); }), ("退出 LumeSpatial", _c.AskQuit) };
        for (int i = 0; i < items.Length; i++)
        {
            g.ColumnDefinitions.Add(new ColumnDefinition());
            var b = new Border { Padding = new Thickness(6), CornerRadius = new CornerRadius(7), Background = Brushes.Transparent, Child = T(items[i].Item1, 12, Fg2, null, TextAlignment.Center), Margin = new Thickness(2, 0, 2, 0) };
            Clickable(b, items[i].Item2, Bg);
            Grid.SetColumn(b, i);
            g.Children.Add(b);
        }
        return new Border { BorderBrush = Sep, BorderThickness = new Thickness(0, 1, 0, 0), Background = Foot, CornerRadius = new CornerRadius(0, 0, 16, 16), Child = g };
    }

    FrameworkElement SettingsBody(EngineState st)
    {
        var s = _c.S;
        var body = new StackPanel { Margin = new Thickness(16, 0, 16, 14) };
        FrameworkElement Line(string title, string? sub, FrameworkElement right, bool first = false) =>
            Separated(Row(Stack(T(title, 13.5), sub == null ? null : T(sub, 12, Fg2)), right), first);
        FrameworkElement Mini(string text, Action a, bool enabled = true) => Button(text, a, false, enabled, 12.5, new Thickness(11, 5, 11, 5));

        body.Children.Add(Line("开机时自动打开 LumeSpatial", null, Switch(s.AutoStart, _c.SetAutoStart), true));
        body.Children.Add(Line("插上眼镜就开启扩展屏", "关掉后，插上眼镜先显示电脑原来的画面", Switch(s.AutoExt, _c.SetAutoExt)));
        var lap = Segmented(new List<(string, string?, bool, Action)>
        {
            ("和主屏一样", null, s.Laptop == LaptopMode.Same, () => _c.SetLaptop(LaptopMode.Same)),
            ("关闭（省电）", null, s.Laptop == LaptopMode.Off, () => _c.SetLaptop(LaptopMode.Off)),
        });
        lap.Margin = new Thickness(0, 8, 0, 0);
        body.Children.Add(Separated(Stack(T("电脑屏幕", 13.5), T("戴眼镜时，电脑自己的屏幕显示什么", 12, Fg2), lap)));
        body.Children.Add(Line("重新校准", "画面慢慢偏了，或者回中不准时用", Mini("校准", _c.Calibrate, st.Running)));
        var keys = new Grid { Margin = new Thickness(0, 6, 0, 4) };
        keys.ColumnDefinitions.Add(new ColumnDefinition());
        keys.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        keys.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(14) });
        keys.ColumnDefinitions.Add(new ColumnDefinition());
        keys.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        var list = new[] { ("回到正前方", "Ctrl+Alt+R"), ("加一块屏", "Ctrl+Alt+="), ("减一块屏", "Ctrl+Alt+−"), ("开关扩展屏", "Ctrl+Alt+L") };
        for (int i = 0; i < list.Length; i++)
        {
            if (i % 2 == 0) keys.RowDefinitions.Add(new RowDefinition { Height = new GridLength(26) });
            var lbl = T(list[i].Item1, 12.5, Fg2);
            lbl.VerticalAlignment = VerticalAlignment.Center;
            Grid.SetRow(lbl, i / 2); Grid.SetColumn(lbl, i % 2 == 0 ? 0 : 3);
            var k = Kbd(list[i].Item2);
            Grid.SetRow(k, i / 2); Grid.SetColumn(k, i % 2 == 0 ? 1 : 4);
            keys.Children.Add(lbl); keys.Children.Add(k);
        }
        body.Children.Add(Separated(Stack(T("快捷键", 13.5), keys)));
        body.Children.Add(Line($"版本 {Controller.Version}", $"支持 {LumeSpatial.Core.GlassesProfile.Current.SupportedText}", Mini("检查更新", _c.CheckUpdate)));
        body.Children.Add(Line("遇到问题", "导出运行记录，发给客服帮你查", Mini("导出日志", _c.ExportLog)));
        return body;
    }
}
