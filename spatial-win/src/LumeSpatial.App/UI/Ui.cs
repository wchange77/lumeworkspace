// 界面小部件：照界面原型 v0.1 的样式（颜色、圆角、开关、分段选择、加减器），用代码搭，状态变了整块重画（同原型的 render()）。
using System.Windows;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Media;
using System.Windows.Media.Effects;
using System.Windows.Shapes;

namespace LumeSpatial.App.UI;

public static class Ui
{
    public static SolidColorBrush B(string hex) { var b = (SolidColorBrush)new BrushConverter().ConvertFromString(hex)!; b.Freeze(); return b; }

    // 原型 :root 颜色
    public static readonly SolidColorBrush Bg = B("#eceef1"), Bg2 = B("#e3e6ea"), Fg = B("#101317"), Fg2 = B("#5d646e"), Fg3 = B("#8a919b"),
        Line = B("#d5d9df"), Card = B("#ffffff"), Acc = B("#ff5a1f"), AccSoft = B("#fff0e9"), Dark = B("#101317"),
        Warn = B("#b54708"), WarnSoft = B("#fff6e5"), WarnFg = B("#7a3b06"), InfoBg = B("#eef3fd"), InfoFg = B("#1f3f7a"),
        Sep = B("#eef0f3"), Foot = B("#fafbfc"), Off = B("#cdd2d9"), Disabled = B("#c3c8cf"), Gray = B("#9aa1ab");

    public static readonly FontFamily Font = new("Microsoft YaHei UI, Segoe UI");

    public static TextBlock T(string text, double size = 13, Brush? fg = null, FontWeight? weight = null, TextAlignment align = TextAlignment.Left, double? lineHeight = null)
    {
        var t = new TextBlock { Text = text, FontSize = size, Foreground = fg ?? Fg, FontWeight = weight ?? FontWeights.Normal, TextAlignment = align, TextWrapping = TextWrapping.Wrap, FontFamily = Font };
        if (lineHeight is double lh) t.LineHeight = lh;
        return t;
    }

    public static FrameworkElement Clickable(FrameworkElement e, Action onClick, Brush? hover = null, bool enabled = true)
    {
        if (!enabled) { e.Opacity = 0.45; return e; }
        e.Cursor = Cursors.Hand;
        if (e is Border b && hover != null)
        {
            var normal = b.Background;
            b.MouseEnter += (_, _) => b.Background = hover;
            b.MouseLeave += (_, _) => b.Background = normal;
        }
        e.MouseLeftButtonUp += (_, ev) => { ev.Handled = true; onClick(); };
        return e;
    }

    /// <summary>原型 .btn / .minibtn / .bigbtn</summary>
    public static Border Button(string text, Action onClick, bool primary = false, bool enabled = true, double fontSize = 13.5, Thickness? pad = null, FrameworkElement? extra = null)
    {
        var sp = new StackPanel { Orientation = Orientation.Horizontal, HorizontalAlignment = HorizontalAlignment.Center };
        sp.Children.Add(T(text, fontSize, primary ? Brushes.White : Fg, FontWeights.SemiBold));
        if (extra != null) { extra.Margin = new Thickness(8, 0, 0, 0); sp.Children.Add(extra); }
        var b = new Border
        {
            Child = sp, CornerRadius = new CornerRadius(10), Padding = pad ?? new Thickness(18, 8, 18, 8),
            Background = primary ? (enabled ? Fg : B("#b9bec6")) : Bg,
        };
        Clickable(b, onClick, primary ? B("#2a2f36") : Bg2, enabled);
        if (!enabled && primary) b.Opacity = 1;
        return b;
    }

    public static Border Kbd(string text) => new()
    {
        Child = T(text, 11.5, Fg2), Background = Card, BorderBrush = Line, BorderThickness = new Thickness(1),
        CornerRadius = new CornerRadius(5), Padding = new Thickness(5, 0, 5, 0), VerticalAlignment = VerticalAlignment.Center,
    };

    /// <summary>原型 .sw 开关</summary>
    public static FrameworkElement Switch(bool on, Action<bool> changed, bool enabled = true)
    {
        var knob = new Ellipse { Width = 18, Height = 18, Fill = Brushes.White, HorizontalAlignment = on ? HorizontalAlignment.Right : HorizontalAlignment.Left, Margin = new Thickness(3),
            Effect = new DropShadowEffect { BlurRadius = 3, ShadowDepth = 1, Opacity = 0.25 } };
        var b = new Border { Width = 42, Height = 24, CornerRadius = new CornerRadius(12), Background = on ? Acc : Off, Child = knob, VerticalAlignment = VerticalAlignment.Center };
        return Clickable(b, () => changed(!on), null, enabled);
    }

    /// <summary>原型 .seg 分段选择</summary>
    public static Border Segmented(IList<(string label, string? small, bool on, Action click)> items, bool enabled = true)
    {
        var g = new UniformGrid1(items.Count);
        foreach (var (label, small, on, click) in items)
        {
            var sp = new StackPanel { HorizontalAlignment = HorizontalAlignment.Center };
            sp.Children.Add(T(label, 13, on ? Fg : Fg2, on ? FontWeights.SemiBold : FontWeights.Normal, TextAlignment.Center));
            if (small != null) sp.Children.Add(T(small, 11, Fg3, null, TextAlignment.Center));
            var cell = new Border { Child = sp, CornerRadius = new CornerRadius(8), Padding = new Thickness(8, 7, 8, 7), Background = on ? Card : Brushes.Transparent };
            if (on) cell.Effect = new DropShadowEffect { BlurRadius = 2, ShadowDepth = 1, Opacity = 0.12 };
            g.Add(on ? cell : Clickable(cell, click, null, enabled));
        }
        return new Border { Background = Bg, CornerRadius = new CornerRadius(10), Padding = new Thickness(3), Child = g.Grid, Opacity = enabled ? 1 : 0.45 };
    }

    sealed class UniformGrid1
    {
        public readonly Grid Grid = new();
        int _i;
        public UniformGrid1(int n) { for (int i = 0; i < n; i++) Grid.ColumnDefinitions.Add(new ColumnDefinition()); }
        public void Add(UIElement e) { Grid.SetColumn(e, _i++); Grid.Children.Add(e); }
    }

    /// <summary>原型 .stepper：− N块 +</summary>
    public static Border Stepper(int n, Action minus, Action plus, bool enabled = true)
    {
        FrameworkElement Btn(string s, bool can, Action a)
        {
            var b = new Border { Width = 40, Height = 36, CornerRadius = new CornerRadius(9), Background = Brushes.Transparent,
                Child = T(s, 20, can ? Fg : Disabled, null, TextAlignment.Center) };
            ((TextBlock)b.Child).VerticalAlignment = VerticalAlignment.Center;
            return can && enabled ? Clickable(b, a, Card) : b;
        }
        var num = new StackPanel { Orientation = Orientation.Horizontal, Width = 52, HorizontalAlignment = HorizontalAlignment.Center, VerticalAlignment = VerticalAlignment.Center };
        var big = T(n.ToString(), 22, Fg, FontWeights.SemiBold);
        num.Children.Add(big);
        var small = T("块", 12, Fg2);
        small.VerticalAlignment = VerticalAlignment.Bottom;
        small.Margin = new Thickness(1, 0, 0, 4);
        num.Children.Add(small);
        var row = new StackPanel { Orientation = Orientation.Horizontal };
        row.Children.Add(Btn("−", n > 1, minus));
        var wrap = new Grid { Width = 52 };
        num.HorizontalAlignment = HorizontalAlignment.Center;
        wrap.Children.Add(num);
        row.Children.Add(wrap);
        row.Children.Add(Btn("+", n < 3, plus));
        return new Border { Background = Bg, CornerRadius = new CornerRadius(12), Padding = new Thickness(3), Child = row, Opacity = enabled ? 1 : 0.45 };
    }

    /// <summary>原型 .layout：示意几块屏怎么排（左右副屏带透视倾斜）</summary>
    public static Border LayoutMini(int[] positions)
    {
        var sp = new StackPanel { Orientation = Orientation.Horizontal, HorizontalAlignment = HorizontalAlignment.Center, VerticalAlignment = VerticalAlignment.Bottom };
        foreach (int p in new[] { -1, 0, 1 })
        {
            if (!positions.Contains(p)) continue;
            bool main = p == 0;
            var b = new Border
            {
                Width = main ? 72 : 64, Height = main ? 42 : 38, CornerRadius = new CornerRadius(5), BorderThickness = new Thickness(1.5),
                BorderBrush = main ? Fg : B("#c3c9d1"), Background = Card, Margin = new Thickness(3, 0, 3, 0), VerticalAlignment = VerticalAlignment.Bottom,
                Child = T(main ? "主屏" : "副屏", 11, main ? Fg : Fg2, main ? FontWeights.SemiBold : FontWeights.Normal, TextAlignment.Center),
            };
            ((TextBlock)b.Child).VerticalAlignment = VerticalAlignment.Center;
            if (!main) b.RenderTransform = new SkewTransform(0, p < 0 ? 8 : -8, p < 0 ? 64 : 0, 19);
            sp.Children.Add(b);
        }
        return new Border
        {
            Height = 58, Margin = new Thickness(0, 10, 0, 2), Padding = new Thickness(0, 10, 0, 0), CornerRadius = new CornerRadius(12), Child = sp,
            Background = new LinearGradientBrush(((SolidColorBrush)B("#f6f7f9")).Color, Colors.White, 90),
        };
    }

    public static Border Banner(string text, IList<(string label, bool primary, Action click)>? acts = null, bool info = false)
    {
        var sp = new StackPanel();
        sp.Children.Add(T(text, 12.5, info ? InfoFg : WarnFg, null, TextAlignment.Left, 18));
        if (acts is { Count: > 0 })
        {
            var row = new StackPanel { Orientation = Orientation.Horizontal, Margin = new Thickness(0, 8, 0, 0) };
            foreach (var (label, pri, click) in acts)
            {
                var b = new Border { Padding = new Thickness(10, 5, 10, 5), CornerRadius = new CornerRadius(7), Margin = new Thickness(0, 0, 8, 0),
                    Background = pri ? Fg : B("#ccffffff"), Child = T(label, 12, pri ? Brushes.White : Fg, FontWeights.SemiBold) };
                row.Children.Add(Clickable(b, click));
            }
            sp.Children.Add(row);
        }
        return new Border { Margin = new Thickness(0, 0, 0, 12), Padding = new Thickness(12, 10, 12, 10), CornerRadius = new CornerRadius(10), Background = info ? InfoBg : WarnSoft, Child = sp };
    }

    /// <summary>LumeSpatial 标志（深色圆角方块里白色主屏 + 两块橙色副屏）</summary>
    public static Border LogoMark(double size = 22)
    {
        var c = new Canvas { Width = 16, Height = 16 };
        void R(double x, double y, double w, double h, Brush f) { var r = new Rectangle { Width = w, Height = h, RadiusX = 0.8, RadiusY = 0.8, Fill = f }; Canvas.SetLeft(r, x); Canvas.SetTop(r, y); c.Children.Add(r); }
        R(1.5, 4.5, 3.2, 7, Acc); R(5.6, 3, 4.8, 10, Brushes.White); R(11.3, 4.5, 3.2, 7, Acc);
        return new Border { Width = size, Height = size, CornerRadius = new CornerRadius(size * 0.27), Background = Dark,
            Child = new Viewbox { Width = size * 0.6, Height = size * 0.6, Child = c } };
    }

    public static Border Separated(UIElement child, bool first = false, double padTop = 11, double padBottom = 11) => new()
    {
        BorderBrush = Sep, BorderThickness = new Thickness(0, first ? 0 : 1, 0, 0), Padding = new Thickness(0, first ? 2 : padTop, 0, padBottom), Child = child,
    };

    public static Grid Row(UIElement left, UIElement? right)
    {
        var g = new Grid();
        g.ColumnDefinitions.Add(new ColumnDefinition());
        g.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        g.Children.Add(left);
        if (right != null) { Grid.SetColumn(right, 1); g.Children.Add(right); if (right is FrameworkElement fe) fe.VerticalAlignment = VerticalAlignment.Center; }
        return g;
    }

    public static StackPanel Stack(params UIElement?[] items)
    {
        var sp = new StackPanel();
        foreach (var i in items) if (i != null) sp.Children.Add(i);
        return sp;
    }
}
