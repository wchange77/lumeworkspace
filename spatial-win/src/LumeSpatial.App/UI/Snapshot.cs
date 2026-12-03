// 界面截图：LumeSpatial.exe --snapshot <目录> 把面板各状态、引导各步画成 PNG（开发/验收用，不显示窗口、不动显示设置）
using System.Windows;
using System.Windows.Media;
using System.Windows.Media.Imaging;
using LumeSpatial.Core;

namespace LumeSpatial.App.UI;

static class Snapshot
{
    public static void Save(FrameworkElement e, string file)
    {
        e.Measure(new Size(double.PositiveInfinity, double.PositiveInfinity));
        e.Arrange(new Rect(new Point(0, 0), e.DesiredSize));
        e.UpdateLayout();
        const double scale = 1.5;
        var size = e.DesiredSize;
        var bmp = new RenderTargetBitmap((int)(size.Width * scale), (int)(size.Height * scale), 96 * scale, 96 * scale, PixelFormats.Pbgra32);
        var bg = new DrawingVisual();
        using (var dc = bg.RenderOpen())
            dc.DrawRectangle(new SolidColorBrush(Color.FromRgb(0xb8, 0xc0, 0xca)), null, new Rect(size));
        bmp.Render(bg);
        bmp.Render(e);
        var enc = new PngBitmapEncoder();
        enc.Frames.Add(BitmapFrame.Create(bmp));
        using var f = File.Create(file);
        enc.Save(f);
    }
}

static class UiSnapshot
{
    public static void Run(string dir)
    {
        Directory.CreateDirectory(dir);
        var c = new Controller(passive: true);
        var panel = new PanelWindow(c);
        var ok = new EngineState { Glasses = GlassesState.Connected, GlassesName = "Test Glasses", Running = true, ImuOk = true };
        void P(string name, EngineState st, Action<Settings>? s = null, bool ext = true, bool settings = false)
        {
            var d = new Settings { Count = 2, Onboarded = true };
            s?.Invoke(d);
            foreach (var pr in typeof(Settings).GetProperties().Where(p => p.CanWrite)) pr.SetValue(c.S, pr.GetValue(d));
            c.Engine.FakeState(st, ext);
            panel.RenderTo(Path.Combine(dir, $"panel_{name}.png"), settings);
        }
        P("01_双屏右", ok);
        P("02_双屏左", ok, s => s.Side = Side.Left);
        P("03_三屏", ok, s => s.Count = 3);
        P("04_单屏空中", ok, s => s.Count = 1);
        P("05_单屏眼前", ok, s => { s.Count = 1; s.Fix1 = Fix1.Head; });
        P("06_扩展屏关", ok with { Running = false }, ext: false);
        P("07_没插眼镜", new EngineState());
        P("07b_不支持的眼镜", new EngineState { Glasses = GlassesState.Unsupported, GlassesName = "XREAL Air 2" });
        P("08_转头断了", ok with { Frozen = true });
        P("09_画面变卡", ok with { Lagging = true, Fps = 31 }, s => s.Count = 3);
        P("10_开启失败", ok with { Running = false, Error = "眼镜没能切换到“扩展”模式，请按 Win+P 选“扩展”" });
        P("11_测试版在运行", ok with { Running = false, OtherInstanceRunning = true });
        P("12_设置", ok, settings: true);
        var ob = new OnboardingWindow(c);
        c.Engine.FakeState(new EngineState());
        ob.RenderTo(Path.Combine(dir, "ob_1_欢迎.png"), 0);
        ob.RenderTo(Path.Combine(dir, "ob_2a_找眼镜.png"), 1);
        c.Engine.FakeState(ok);
        ob.RenderTo(Path.Combine(dir, "ob_2b_找到眼镜.png"), 1);
        c.Engine.FakeState(new EngineState { Glasses = GlassesState.Unsupported, GlassesName = "XREAL Air 2" });
        ob.RenderTo(Path.Combine(dir, "ob_2c_不支持的眼镜.png"), 1);
        c.Engine.FakeState(ok);
        ob.RenderTo(Path.Combine(dir, "ob_3a_驱动.png"), 2);
        ob.RenderTo(Path.Combine(dir, "ob_3b_驱动好了.png"), 2, "granted");
        ob.RenderTo(Path.Combine(dir, "ob_3c_没驱动.png"), 2, "missing");
        ob.RenderTo(Path.Combine(dir, "ob_3d_安装中.png"), 2, "installing");
        ob.RenderTo(Path.Combine(dir, "ob_3e_拒绝授权.png"), 2, "denied");
        ob.RenderTo(Path.Combine(dir, "ob_3f_安装失败.png"), 2, "failed");
        ob.RenderTo(Path.Combine(dir, "ob_4a_校准中.png"), 3, "ing", 0.6);
        ob.RenderTo(Path.Combine(dir, "ob_4b_校准好了.png"), 3, "done");
        ob.RenderTo(Path.Combine(dir, "ob_5_选屏数.png"), 4);
        new MessageWindow("退出 LumeSpatial？", "眼镜里的副屏会关闭，上面的窗口会移回电脑屏幕。", new[] { ("取消", false), ("退出", true) }).Let(w =>
            Save(w, Path.Combine(dir, "dlg_退出确认.png")));
    }

    static void Save(MessageWindow w, string file) => Snapshot.Save((FrameworkElement)w.Content, file);
    static void Let<T>(this T t, Action<T> a) => a(t);
}
