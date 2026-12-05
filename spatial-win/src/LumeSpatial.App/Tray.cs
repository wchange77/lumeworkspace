// 任务栏右下角的 LumeSpatial 图标：左键开/收面板；右键菜单；有问题时图标上加一个橙色小点（产品定义第六节）
using System.Drawing;
using System.Windows.Forms;

namespace LumeSpatial.App;

public sealed class Tray : IDisposable
{
    readonly NotifyIcon _icon;
    readonly Icon _normal, _alert;
    bool _alertOn;

    public Tray(Controller c)
    {
        var stream = System.Windows.Application.GetResourceStream(new Uri("pack://application:,,,/Assets/spatial.ico"))!.Stream;
        _normal = new Icon(stream, SystemInformation.SmallIconSize);
        _alert = WithDot(_normal);
        _icon = new NotifyIcon { Icon = _normal, Text = "LumeSpatial", Visible = true };
        _icon.MouseClick += (_, e) => { if (e.Button == MouseButtons.Left) c.TogglePanel(); };
        var menu = new ContextMenuStrip();
        menu.Items.Add("打开 LumeSpatial 面板", null, (_, _) => c.TogglePanel());
        menu.Items.Add("使用帮助", null, (_, _) => c.ShowHelp());
        menu.Items.Add(new ToolStripSeparator());
        menu.Items.Add("退出 LumeSpatial", null, (_, _) => c.AskQuit());
        _icon.ContextMenuStrip = menu;
    }

    /// <summary>在图标右上角画橙色小点（启动时只做一次；GetHicon 的句柄随进程结束释放）</summary>
    static Icon WithDot(Icon baseIcon)
    {
        using var bmp = baseIcon.ToBitmap();
        using (var g = Graphics.FromImage(bmp))
        {
            g.SmoothingMode = System.Drawing.Drawing2D.SmoothingMode.AntiAlias;
            int d = Math.Max(6, bmp.Width * 3 / 8);
            g.FillEllipse(new SolidBrush(Color.FromArgb(255, 90, 31)), bmp.Width - d, 0, d, d);
            g.DrawEllipse(new Pen(Color.White, 1), bmp.Width - d, 0, d - 1, d - 1);
        }
        return Icon.FromHandle(bmp.GetHicon());
    }

    public void SetAlert(bool on)
    {
        if (on == _alertOn) return;
        _alertOn = on;
        _icon.Icon = on ? _alert : _normal;
    }

    public void Balloon(string title, string text) => _icon.ShowBalloonTip(5000, title, text, ToolTipIcon.None);

    public void Dispose()
    {
        _icon.Visible = false;
        _icon.Dispose();
    }
}
