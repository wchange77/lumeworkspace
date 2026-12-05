// 确认框（退出确认、帮助）与首次引导（产品定义 5.2，五步：欢迎 → 连接眼镜 → 安装驱动 → 校准 → 选屏数）
using System.Windows;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Media;
using System.Windows.Media.Effects;
using System.Windows.Shapes;
using System.Windows.Threading;
using LumeSpatial.Core;
using static LumeSpatial.App.UI.Ui;

namespace LumeSpatial.App.UI;

/// <summary>白底圆角卡片窗口的公共外壳</summary>
public abstract class CardWindow : Window
{
    protected readonly Border Card;
    protected readonly Border TitleBar;

    protected CardWindow(string title, double width)
    {
        Title = title;
        WindowStyle = WindowStyle.None;
        AllowsTransparency = true;
        Background = Brushes.Transparent;
        ResizeMode = ResizeMode.NoResize;
        SizeToContent = SizeToContent.Height;
        Width = width + 60;
        WindowStartupLocation = WindowStartupLocation.CenterScreen;
        Topmost = true;
        FontFamily = Font;
        Icon = System.Windows.Media.Imaging.BitmapFrame.Create(new Uri("pack://application:,,,/Assets/spatial.ico"));
        TitleBar = new Border { Height = 34, BorderBrush = Sep, BorderThickness = new Thickness(0, 0, 0, 1), Padding = new Thickness(12, 0, 8, 0) };
        var tg = new Grid();
        var tt = T(title, 12, Fg2);
        tt.VerticalAlignment = VerticalAlignment.Center;
        tg.Children.Add(tt);
        var close = T("✕", 12, Fg3, null, TextAlignment.Center);
        close.VerticalAlignment = VerticalAlignment.Center;
        var cb = new Border { Width = 28, Height = 24, CornerRadius = new CornerRadius(6), HorizontalAlignment = HorizontalAlignment.Right, Background = Brushes.Transparent, Child = close };
        Clickable(cb, Close, Bg);
        tg.Children.Add(cb);
        TitleBar.Child = tg;
        TitleBar.MouseLeftButtonDown += (_, e) => { if (e.ButtonState == MouseButtonState.Pressed) DragMove(); };
        Card = new Border
        {
            Width = width, Margin = new Thickness(30), CornerRadius = new CornerRadius(16), Background = Card0,
            BorderBrush = B("#33101317"), BorderThickness = new Thickness(0.5),
            Effect = new DropShadowEffect { BlurRadius = 40, ShadowDepth = 12, Direction = 270, Opacity = 0.35 },
        };
        Content = Card;
        KeyDown += (_, e) => { if (e.Key == Key.Escape) Close(); };
    }

    static readonly Brush Card0 = Ui.Card;
}

public sealed class MessageWindow : CardWindow
{
    public MessageWindow(string title, string text, (string label, bool primary)[] buttons) : base(title, 400)
    {
        var sp = new StackPanel { Margin = new Thickness(24, 22, 24, 18) };
        sp.Children.Add(T(title, 17, Fg, FontWeights.Bold));
        var p = T(text, 13.5, Fg2, null, TextAlignment.Left, 21);
        p.Margin = new Thickness(0, 8, 0, 0);
        sp.Children.Add(p);
        var row = new StackPanel { Orientation = Orientation.Horizontal, HorizontalAlignment = HorizontalAlignment.Right, Margin = new Thickness(0, 18, 0, 0) };
        foreach (var (label, primary) in buttons)
        {
            var b = Button(label, () => { DialogResult = primary; Close(); }, primary);
            b.Margin = new Thickness(10, 0, 0, 0);
            row.Children.Add(b);
        }
        sp.Children.Add(row);
        Card.Child = sp;
    }
}

public sealed class OnboardingWindow : CardWindow
{
    const int Steps = 5;
    readonly Controller _c;
    readonly DispatcherTimer _timer = new() { Interval = TimeSpan.FromMilliseconds(100) };
    int _step, _count;
    string _sub = "";            // 当前步骤的小状态：驱动 granted/denied，校准 ing/done
    DateTime _calibStart;
    double _calibK;

    public OnboardingWindow(Controller c) : base("欢迎使用 LumeSpatial", 470)
    {
        _c = c;
        _count = c.S.Count > 0 ? c.S.Count : c.Recommended;
        ShowInTaskbar = true;
        Topmost = false;
        _timer.Tick += (_, _) => Tick();
        _timer.Start();
        c.Changed += OnChanged;
        Closed += (_, _) => { _timer.Stop(); c.Changed -= OnChanged; };
        Render();
    }

    void OnChanged() { if (_step == 1) Render(); }

    /// <summary>界面截图（--snapshot）</summary>
    public void RenderTo(string file, int step, string sub = "", double calibK = 0)
    {
        _timer.Stop();
        (_step, _sub, _calibK) = (step, sub, calibK);
        Render();
        Snapshot.Save(Card, file);
    }

    void Tick()
    {
        if (_step != 3 || _sub != "ing") return;
        var st = _c.Engine.Imu.Get();
        if (!st.Connected || st.LastPacketAge > 1) { _sub = "noimu"; Render(); return; }
        _calibK = Math.Min(1, (DateTime.UtcNow - _calibStart).TotalSeconds / 2.0);
        if (_calibK >= 1) { _sub = "done"; Log.Write("[引导] 校准完成"); }
        Render();
    }

    void Go(int step)
    {
        _step = Math.Clamp(step, 0, Steps - 1);
        _sub = _step == 2 && Vdd.DriverInstalled() ? "granted" : "";
        Render();
    }

    void Render()
    {
        var sp = new StackPanel { Margin = new Thickness(30, 26, 30, 22), MinHeight = 300 };
        var bar = new Grid { Margin = new Thickness(0, 0, 0, 22) };
        for (int i = 0; i < Steps; i++)
        {
            bar.ColumnDefinitions.Add(new ColumnDefinition());
            var r = new Border { Height = 3, CornerRadius = new CornerRadius(2), Background = i <= _step ? Acc : B("#e6e9ed"), Margin = new Thickness(i == 0 ? 0 : 3, 0, i == Steps - 1 ? 0 : 3, 0) };
            Grid.SetColumn(r, i);
            bar.Children.Add(r);
        }
        sp.Children.Add(bar);
        var (h, p, vis, foot) = StepContent(_c.State);
        sp.Children.Add(T(h, 21, Fg, FontWeights.Bold, TextAlignment.Left, 27));
        var pp = T(p, 13.5, Fg2, null, TextAlignment.Left, 21);
        pp.Margin = new Thickness(0, 8, 0, 0);
        sp.Children.Add(pp);
        var v = new Grid { MinHeight = 140, Margin = new Thickness(0, 16, 0, 16) };
        vis.HorizontalAlignment = HorizontalAlignment.Center;
        vis.VerticalAlignment = VerticalAlignment.Center;
        v.Children.Add(vis);
        sp.Children.Add(v);
        sp.Children.Add(foot);
        var wrap = new StackPanel();
        if (TitleBar.Parent is Panel old) old.Children.Remove(TitleBar);   // 上一次画的外壳还挂着它
        wrap.Children.Add(TitleBar);
        wrap.Children.Add(sp);
        Card.Child = wrap;
    }

    async void InstallDriver()
    {
        if (Vdd.DriverInstalled()) { _sub = "granted"; Render(); return; }
        _sub = "installing";
        Render();
        var r = await Task.Run(SystemInfo.InstallDriver);
        if (_step != 2) return;                    // 等待期间窗口被关或换了步骤：结果不再显示（_sub 已属于别的步骤）
        _sub = r switch
        {
            SystemInfo.DriverResult.Ok => "granted",
            SystemInfo.DriverResult.NeedsRestart => "restart",
            SystemInfo.DriverResult.Denied => "denied",
            SystemInfo.DriverResult.NoScript => "missing",
            _ => "failed",
        };
        Render();
    }

    FrameworkElement Foot(bool back, FrameworkElement? next)
    {
        var g = new Grid();
        if (back)
        {
            var b = T("上一步", 13.5, Fg2, FontWeights.SemiBold);
            var bb = new Border { Padding = new Thickness(6, 9, 6, 9), Background = Brushes.Transparent, Child = b, HorizontalAlignment = HorizontalAlignment.Left };
            Clickable(bb, () => Go(_step - 1));
            g.Children.Add(bb);
        }
        if (next != null) { next.HorizontalAlignment = HorizontalAlignment.Right; g.Children.Add(next); }
        return g;
    }

    static FrameworkElement Found(string title, string sub)
    {
        var mark = new Border { Width = 46, Height = 46, CornerRadius = new CornerRadius(23), Background = Acc, Child = T("✓", 22, Brushes.White, FontWeights.Bold, TextAlignment.Center) };
        ((TextBlock)mark.Child).VerticalAlignment = VerticalAlignment.Center;
        var row = new StackPanel { Orientation = Orientation.Horizontal };
        row.Children.Add(mark);
        var t = Stack(T(title, 15, Fg, FontWeights.Bold), T(sub, 12, Fg2));
        t.Margin = new Thickness(14, 0, 0, 0);
        t.VerticalAlignment = VerticalAlignment.Center;
        row.Children.Add(t);
        return new Border { Background = Bg, CornerRadius = new CornerRadius(12), Padding = new Thickness(16, 14, 16, 14), Child = row, Width = 400 };
    }

    static FrameworkElement Spinner(string text)
    {
        var ring = new Ellipse { Width = 34, Height = 34, StrokeThickness = 3, Stroke = B("#e6e9ed") };
        var arc = new Ellipse { Width = 34, Height = 34, StrokeThickness = 3, Stroke = Acc, StrokeDashArray = new DoubleCollection { 8, 100 }, RenderTransformOrigin = new Point(0.5, 0.5) };
        var rt = new RotateTransform();
        arc.RenderTransform = rt;
        rt.BeginAnimation(RotateTransform.AngleProperty, new System.Windows.Media.Animation.DoubleAnimation(0, 360, TimeSpan.FromSeconds(0.9)) { RepeatBehavior = System.Windows.Media.Animation.RepeatBehavior.Forever });
        var g = new Grid { Width = 34, Height = 34, Margin = new Thickness(0, 0, 0, 12) };
        g.Children.Add(ring);
        g.Children.Add(arc);
        return Stack(g, T(text, 12, Fg2, null, TextAlignment.Center, 18));
    }

    (string h, string p, FrameworkElement vis, FrameworkElement foot) StepContent(EngineState st)
    {
        switch (_step)
        {
            case 0:
                return ("用眼镜多开几块屏幕", "LumeSpatial 让眼镜变成最多 3 块显示器：中间是主屏，转头看左右的副屏。只要 1 分钟设置。",
                        Screens3(), Foot(false, Button("开始设置", () => Go(1), true)));
            case 1:
                if (st.Glasses == GlassesState.Unsupported)
                    return ("这副眼镜暂时不支持", $"识别到的眼镜：{st.GlassesName}。LumeSpatial 目前只支持：{LumeSpatial.Core.GlassesProfile.Current.SupportedText}。",
                            Banner($"请换成受支持的眼镜（{LumeSpatial.Core.GlassesProfile.Current.SupportedText}），插好后这里会自动继续。"), Foot(true, Button("下一步", () => { }, true, false)));
                if (st.Glasses != GlassesState.Connected)
                    return ("把眼镜插到电脑上", "用眼镜自带的 USB-C 线连接电脑，等眼镜亮屏。",
                            Spinner("正在找眼镜…\n没反应？换一个 USB-C 口试试，或者确认线是眼镜自带的那根。"), Foot(true, Button("下一步", () => { }, true, false)));
                return ("找到你的眼镜了", "确认眼镜里能看到电脑画面，就可以继续。",
                        Found(st.GlassesName, "已连接 · 1920×1080"), Foot(true, Button("下一步", () => Go(2), true)));
            case 2:
                // 驱动一般已由安装包装好 → 进来就是"驱动装好了"。没装（或被删）时"安装"按钮提权运行 install_driver.ps1（v1.0.6 修 KI-05）
                // _sub：""未装 / installing 安装中 / granted 装好 / denied UAC 被拒 / failed 脚本失败 / missing 找不到安装脚本（开发版）
                {
                    const string title = "安装 LumeSpatial 显示驱动", why = "Windows 需要这个驱动才能多出几块屏幕。";
                    if (_sub == "granted")
                        return (title, why, Found("驱动装好了", "以后不用再设置"), Foot(true, Button("下一步", () => Go(3), true)));
                    if (_sub == "restart")
                        return (title, why, Found("驱动装好了", "需要重启电脑才能生效，重启后再打开 LumeSpatial"), Foot(true, Button("下一步", () => Go(3), true)));
                    if (_sub == "installing")
                        return (title, why, Spinner("正在安装显示驱动（约 10–30 秒）…\n系统询问时请选“是”。"), Foot(false, Button("安装", () => { }, true, false)));
                    FrameworkElement vis2 = _sub switch
                    {
                        "denied" => Banner("没有安装驱动，LumeSpatial 没法在眼镜里多出屏幕。点“再试一次”，系统询问时选“是”。"),
                        "failed" => Banner("驱动没装上。可以再试一次；还不行请重新运行 LumeSpatial 安装程序，或导出日志发给客服。"),
                        "missing" => Banner("找不到驱动安装文件。请重新运行 LumeSpatial 安装程序后再试。"),
                        _ => T("点下面的按钮，按提示操作", 12, Fg2, null, TextAlignment.Center),
                    };
                    return (title, why + "点“安装”后系统会问你是否允许，选“是”。只需要装这一次。", vis2,
                            Foot(true, Button(_sub == "" ? "安装" : "再试一次", InstallDriver, true)));
                }
            case 3:
                {
                    string ringText = _sub == "done" ? "好了" : _sub == "ing" ? "别动…" : "准备好";
                    FrameworkElement vis = Ring(_sub == "done" ? 1 : _sub == "ing" ? _calibK : 0, ringText);
                    if (_sub == "noimu") vis = Banner("没收到转头数据。请把眼镜线拔下来，再插上，然后点“开始校准”。");
                    var next = _sub == "done" ? Button("下一步", () => Go(4), true)
                             : Button("开始校准", () => { _sub = "ing"; _calibStart = DateTime.UtcNow; _calibK = 0; _c.Engine.Imu.Recalibrate(); Render(); }, true, _sub != "ing");
                    return ("戴上眼镜，看正前方", "头保持不动 2 秒，LumeSpatial 会记住哪里是“正前方”。以后画面偏了，按 Ctrl+Alt+R 就能回来。", vis, Foot(true, next));
                }
            default:
                {
                    bool over = _count > _c.Recommended;
                    var vis = Stack(Stepper(_count, () => { _count = Math.Max(1, _count - 1); Render(); }, () => { _count = Math.Min(3, _count + 1); Render(); }),
                                    LayoutMini(ScreenModel.Positions(_count, _c.S.Side)),
                                    T(over ? $"这台电脑推荐 {_c.Recommended} 块，{_count} 块可能会卡" : " ", 12, over ? Warn : Fg2, null, TextAlignment.Center));
                    ((FrameworkElement)((StackPanel)vis).Children[0]).HorizontalAlignment = HorizontalAlignment.Center;
                    ((StackPanel)vis).Width = 400;
                    return ("要几块屏幕？", $"根据你的电脑（{_c.PcKind}），推荐 {_c.Recommended} 块。之后随时可以在 LumeSpatial 面板里用 + − 调整。", vis,
                            Foot(true, Button("开始使用", () => { _c.FinishOnboarding(_count); Close(); }, true)));
                }
        }
    }

    static FrameworkElement Screens3()
    {
        var c = new Canvas { Width = 260, Height = 110 };
        void R(double x, double y, double w, double h, double angle, Brush stroke, double th)
        {
            var r = new Rectangle { Width = w, Height = h, RadiusX = 5, RadiusY = 5, Fill = Brushes.White, Stroke = stroke, StrokeThickness = th, RenderTransformOrigin = new Point(0.5, 0.5), RenderTransform = new RotateTransform(angle) };
            Canvas.SetLeft(r, x); Canvas.SetTop(r, y); c.Children.Add(r);
        }
        R(8, 24, 70, 44, 8, B("#c3c9d1"), 2);
        R(182, 24, 70, 44, -8, B("#c3c9d1"), 2);
        R(88, 14, 84, 54, 0, Fg, 2.2);
        var head = new Ellipse { Width = 18, Height = 18, Fill = Fg };
        Canvas.SetLeft(head, 121); Canvas.SetTop(head, 87);
        c.Children.Add(head);
        foreach (var x2 in new[] { 100.0, 160.0 })
            c.Children.Add(new Line { X1 = 130, Y1 = 86, X2 = x2, Y2 = 70, Stroke = Acc, StrokeThickness = 1.6, StrokeDashArray = new DoubleCollection { 2, 2 } });
        return c;
    }

    static FrameworkElement Ring(double k, string text)
    {
        var g = new Grid { Width = 96, Height = 96 };
        g.Children.Add(new Ellipse { StrokeThickness = 6, Stroke = B("#eceef1") });
        if (k > 0)
        {
            double a = Math.Min(k, 0.9999) * 2 * Math.PI, r = 42;
            var fig = new PathFigure { StartPoint = new Point(48, 6) };
            fig.Segments.Add(new ArcSegment(new Point(48 + r * Math.Sin(a), 48 - r * Math.Cos(a)), new Size(r, r), 0, a > Math.PI, SweepDirection.Clockwise, true));
            g.Children.Add(new System.Windows.Shapes.Path { Data = new PathGeometry(new[] { fig }), Stroke = Acc, StrokeThickness = 6, StrokeStartLineCap = PenLineCap.Round, StrokeEndLineCap = PenLineCap.Round });
        }
        var t = T(text, 15, Fg, FontWeights.SemiBold, TextAlignment.Center);
        t.VerticalAlignment = VerticalAlignment.Center;
        g.Children.Add(t);
        return g;
    }
}
