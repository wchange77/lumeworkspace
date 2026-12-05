// 把一块屏上的应用窗口整体搬到另一块屏。移植自测试版 window_mover.py。
// 用途：① 启动时眼镜屏上的窗口（会被眼镜画面盖住、鼠标也到不了）搬到主屏 ② 减屏时被去掉的那块屏上的窗口搬到主屏（产品定义 5.3：不能丢）
using static LumeSpatial.Core.Native;

namespace LumeSpatial.Core;

public static class WindowMover
{
    const int WS_EX_TOOLWINDOW = 0x80, DWMWA_CLOAKED = 14;

    static bool IsAppWindow(IntPtr h, uint ownPid)
    {
        if (!IsWindowVisible(h) || IsIconic(h)) return false;
        if (GetWindow(h, 4) != IntPtr.Zero) return false;                       // GW_OWNER：对话框跟着主窗口走
        if (((long)GetWindowLongPtr(h, -20) & WS_EX_TOOLWINDOW) != 0) return false;
        DwmGetWindowAttribute(h, DWMWA_CLOAKED, out int cloaked, 4);
        if (cloaked != 0) return false;                                          // 其他虚拟桌面上的 / UWP 挂起的
        GetWindowThreadProcessId(h, out uint pid);
        if (pid == ownPid) return false;
        GetWindowRect(h, out var r);
        return r.Width > 40 && r.Height > 40;
    }

    /// <summary>属于该屏的应用窗口（Z 序从上到下）。"属于" = MonitorFromWindow（与 Windows 自己的判断一致；不能用中心点：
    /// 微信从最小化还原成 1942×1091 时中心点落在所有屏幕之外）</summary>
    public static List<IntPtr> WindowsOn(DisplayInfo mon)
    {
        uint own = (uint)Environment.ProcessId;
        var target = MonitorFromPoint(new POINT(mon.X + mon.W / 2, mon.Y + mon.H / 2), 0);
        var res = new List<IntPtr>();
        if (target == IntPtr.Zero) return res;
        EnumWindows((h, _) =>
        {
            if (IsAppWindow(h, own) && MonitorFromWindow(h, 0) == target) res.Add(h);
            return true;
        }, IntPtr.Zero);
        return res;
    }

    public sealed record Snap(IntPtr Hwnd, int Dx, int Dy, int W, int H, bool Zoomed);

    public static List<Snap> Snapshot(DisplayInfo mon) => WindowsOn(mon).Select(h =>
    {
        GetWindowRect(h, out var r);
        return new Snap(h, r.Left - mon.X, r.Top - mon.Y, r.Width, r.Height, IsZoomed(h));
    }).ToList();

    /// <summary>按相对位置放到 dst 屏（从下往上放，保持叠放顺序）；比目标屏大的缩进屏内。返回搬动数量</summary>
    public static int MoveSnapshot(List<Snap> snap, int srcW, int srcH, DisplayInfo dst)
    {
        var fix = new List<(IntPtr, int, int, int, int)>();
        int moved = 0;
        foreach (var s in Enumerable.Reverse(snap))
        {
            if (!IsWindow(s.Hwnd) || IsIconic(s.Hwnd)) continue;
            double sx = dst.W / (double)srcW, sy = dst.H / (double)srcH;
            int nx = dst.X + (int)Math.Round(s.Dx * sx), ny = dst.Y + (int)Math.Round(s.Dy * sy);
            int nw = (int)Math.Round(s.W * sx), nh = (int)Math.Round(s.H * sy);
            if (s.Zoomed)
            {
                ShowWindow(s.Hwnd, 9);                                          // SW_RESTORE
                (nx, ny, nw, nh) = (dst.X + 40, dst.Y + 40, Math.Min(nw, dst.W - 80), Math.Min(nh, dst.H - 80));
            }
            else
            {
                nw = Math.Min(nw, dst.W); nh = Math.Min(nh, dst.H);
                nx = Math.Max(dst.X, Math.Min(nx, dst.X + dst.W - nw));
                ny = Math.Max(dst.Y, Math.Min(ny, dst.Y + dst.H - nh));
            }
            SetWindowPos(s.Hwnd, IntPtr.Zero, nx, ny, nw, nh, SWP_NOZORDER | SWP_NOACTIVATE);
            SetWindowPos(s.Hwnd, IntPtr.Zero, nx, ny, nw, nh, SWP_NOZORDER | SWP_NOACTIVATE);   // DPI 变化后再定一次尺寸
            if (s.Zoomed) ShowWindow(s.Hwnd, 3);                                // SW_MAXIMIZE
            else fix.Add((s.Hwnd, nx, ny, nw, nh));
            Log.Write($"[窗口] {WindowText(s.Hwnd)} → ({nx},{ny}) {nw}×{nh}{(s.Zoomed ? " 最大化" : "")}");
            moved++;
        }
        // 微信/Qt 收到 DPI 变化后会异步再缩放一次窗口 → 稍后按目标尺寸再校正
        if (fix.Count > 0)
        {
            Thread.Sleep(300);
            foreach (var (h, x, y, w, hh) in fix)
                if (IsWindow(h) && !IsIconic(h) && GetWindowRect(h, out var r) && (r.Left, r.Top, r.Width, r.Height) != (x, y, w, hh))
                    SetWindowPos(h, IntPtr.Zero, x, y, w, hh, SWP_NOZORDER | SWP_NOACTIVATE);
        }
        return moved;
    }

    public static int Move(DisplayInfo src, DisplayInfo dst) => MoveSnapshot(Snapshot(src), src.W, src.H, dst);
}
