// 渲染线程自己的两个 Win32 窗口（不走 WPF，免得界面线程卡顿拖住眼镜画面）：
//   GlassesWindow  铺满眼镜屏的无边框置顶窗口：不抢焦点、不进任务栏/Alt+Tab
//   Blackout       "电脑屏幕：关闭"时盖在电脑屏上的黑窗口：WDA_EXCLUDEFROMCAPTURE（屏上黑、桌面复制拍到的是下面的真实内容）、
//                  鼠标穿透；进程退出/崩溃时随之消失，电脑屏立即恢复可见（天然安全）。比屏矮 1 像素：铺满整屏的置顶窗口
//                  会被 Windows 当成"全屏应用"自动开勿扰（微信等通知不弹）
using System.Runtime.InteropServices;
using LumeSpatial.Core;
using static LumeSpatial.Core.Native;

namespace LumeSpatial.App.Render;

static class Win32Window
{
    delegate IntPtr WndProc(IntPtr h, uint m, IntPtr w, IntPtr l);

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    struct WNDCLASSEXW
    {
        public int cbSize; public uint style; public IntPtr lpfnWndProc; public int cbClsExtra, cbWndExtra;
        public IntPtr hInstance, hIcon, hCursor, hbrBackground; public string? lpszMenuName; public string lpszClassName; public IntPtr hIconSm;
    }
    [StructLayout(LayoutKind.Sequential)]
    public struct MSG { public IntPtr hwnd; public uint message; public IntPtr wParam, lParam; public uint time; public POINT pt; }

    [DllImport("user32", CharSet = CharSet.Unicode)] static extern ushort RegisterClassExW(ref WNDCLASSEXW wc);
    [DllImport("user32", CharSet = CharSet.Unicode)]
    static extern IntPtr CreateWindowExW(uint ex, string cls, string title, uint style, int x, int y, int w, int h, IntPtr parent, IntPtr menu, IntPtr inst, IntPtr param);
    [DllImport("user32")] public static extern bool DestroyWindow(IntPtr h);
    [DllImport("user32")] static extern IntPtr DefWindowProcW(IntPtr h, uint m, IntPtr w, IntPtr l);
    [DllImport("user32")] public static extern bool PeekMessageW(out MSG msg, IntPtr h, uint min, uint max, uint remove);
    [DllImport("user32")] public static extern bool TranslateMessage(ref MSG msg);
    [DllImport("user32")] public static extern IntPtr DispatchMessageW(ref MSG msg);
    [DllImport("user32")] public static extern bool SetLayeredWindowAttributes(IntPtr h, uint key, byte alpha, uint flags);
    [DllImport("kernel32")] static extern IntPtr GetModuleHandleW(IntPtr name);
    [DllImport("gdi32")] static extern IntPtr GetStockObject(int obj);
    [DllImport("imm32")] public static extern IntPtr ImmAssociateContext(IntPtr h, IntPtr himc);

    static readonly WndProc Proc = (h, m, w, l) =>
        m == 0x0021 ? new IntPtr(3)                                    // WM_MOUSEACTIVATE → MA_NOACTIVATE
        : m == 0x0010 ? IntPtr.Zero                                    // WM_CLOSE：不让 Alt+F4 等关掉
        : DefWindowProcW(h, m, w, l);
    static readonly HashSet<string> Registered = new();

    public static IntPtr Create(string cls, string title, uint exStyle, int x, int y, int w, int h, bool blackBg)
    {
        var inst = GetModuleHandleW(IntPtr.Zero);
        lock (Registered)
        {
            if (Registered.Add(cls))
            {
                var wc = new WNDCLASSEXW
                {
                    cbSize = Marshal.SizeOf<WNDCLASSEXW>(), lpfnWndProc = Marshal.GetFunctionPointerForDelegate(Proc),
                    hInstance = inst, lpszClassName = cls, hbrBackground = blackBg ? GetStockObject(4) : IntPtr.Zero,
                };
                RegisterClassExW(ref wc);
            }
        }
        return CreateWindowExW(exStyle, cls, title, 0x80000000u, x, y, w, h, IntPtr.Zero, IntPtr.Zero, inst, IntPtr.Zero);   // WS_POPUP
    }

    /// <summary>处理本线程的窗口消息（渲染循环里每轮调用）</summary>
    public static void Pump()
    {
        while (PeekMessageW(out var msg, IntPtr.Zero, 0, 0, 1))
        {
            TranslateMessage(ref msg);
            DispatchMessageW(ref msg);
        }
    }

    public const uint WS_EX_TOPMOST = 0x8, WS_EX_TRANSPARENT = 0x20, WS_EX_TOOLWINDOW = 0x80, WS_EX_LAYERED = 0x80000, WS_EX_NOACTIVATE = 0x08000000;
}

public sealed class GlassesWindow : IDisposable
{
    public IntPtr Hwnd { get; }
    DisplayInfo _rect;
    POINT _center;
    DateTime _lastGuard;
    public int Raised { get; private set; }

    public GlassesWindow(DisplayInfo glasses)
    {
        _rect = glasses;
        Hwnd = Win32Window.Create("LumeSpatialGlasses", "LumeSpatial 眼镜画面", Win32Window.WS_EX_TOPMOST | Win32Window.WS_EX_TOOLWINDOW | Win32Window.WS_EX_NOACTIVATE,
                                  glasses.X, glasses.Y, glasses.W, glasses.H, true);
        if (Hwnd == IntPtr.Zero) throw new SpatialException("眼镜画面窗口创建失败");
        Win32Window.ImmAssociateContext(Hwnd, IntPtr.Zero);
        ShowWindow(Hwnd, 4);                                                            // SW_SHOWNOACTIVATE
        Place(glasses);
    }

    public void Place(DisplayInfo glasses)
    {
        _rect = glasses;
        _center = new POINT(glasses.X + glasses.W / 2, glasses.Y + glasses.H / 2);
        SetWindowPos(Hwnd, HWND_TOPMOST, glasses.X, glasses.Y, glasses.W, glasses.H, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }

    /// <summary>别的置顶窗口盖住眼镜屏时把本窗口重新提到最上层（不抢焦点），每 0.1 秒查一次。
    /// 测试版 2026-10-12：微信截图（Alt+A）浮层是覆盖整个虚拟桌面的置顶窗口，后置顶会把眼镜屏盖成静态图</summary>
    public void Guard(DateTime now)
    {
        if ((now - _lastGuard).TotalSeconds < 0.1) return;
        _lastGuard = now;
        var top = GetAncestor(WindowFromPoint(_center), 2);                            // GA_ROOT
        if (top != IntPtr.Zero && top != Hwnd)
        {
            SetWindowPos(Hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOSIZE | SWP_NOMOVE | SWP_NOACTIVATE);
            Raised++;
        }
    }

    public void Dispose() => Win32Window.DestroyWindow(Hwnd);
}

public sealed class Blackout : IDisposable
{
    IntPtr _hwnd;
    bool _shown;
    DateTime _last;
    Native.RECT _rect;
    public bool Ok => _hwnd != IntPtr.Zero;

    public Blackout()
    {
        _hwnd = Win32Window.Create("LumeSpatialBlackout", "LumeSpatial 电脑屏幕已关闭",
            Win32Window.WS_EX_TOPMOST | Win32Window.WS_EX_TRANSPARENT | Win32Window.WS_EX_TOOLWINDOW | Win32Window.WS_EX_LAYERED | Win32Window.WS_EX_NOACTIVATE,
            0, 0, 1, 1, true);
        if (_hwnd == IntPtr.Zero) return;
        Win32Window.SetLayeredWindowAttributes(_hwnd, 0, 255, 0x2);                   // LWA_ALPHA 不透明（分层才能鼠标穿透）
        // 排除捕获失败（Win10 2004 以前）→ 黑幕会被拍进眼镜，主屏在眼镜里变黑 → 宁可不用
        if (!SetWindowDisplayAffinity(_hwnd, 0x11))
        {
            Log.Write("[电脑屏幕] 本机不支持不被捕获的窗口，不能关闭电脑屏幕");
            Win32Window.DestroyWindow(_hwnd);
            _hwnd = IntPtr.Zero;
        }
    }

    public void Show(bool on, Native.RECT main)
    {
        if (!Ok || (on == _shown && main.Equals(_rect))) return;
        _shown = on;
        _rect = main;
        if (on) SetWindowPos(_hwnd, HWND_TOPMOST, main.Left, main.Top, main.Width, main.Height - 1, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        else ShowWindow(_hwnd, 0);
    }

    /// <summary>任务管理器、截图浮层等后置顶会盖住黑幕 → 每 0.5 秒提回最上层</summary>
    public void Enforce(DateTime now)
    {
        if (!_shown || (now - _last).TotalSeconds < 0.5) return;
        _last = now;
        SetWindowPos(_hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOSIZE | SWP_NOMOVE | SWP_NOACTIVATE);
    }

    public void Dispose()
    {
        if (_hwnd != IntPtr.Zero) Win32Window.DestroyWindow(_hwnd);
        _hwnd = IntPtr.Zero;
    }
}
