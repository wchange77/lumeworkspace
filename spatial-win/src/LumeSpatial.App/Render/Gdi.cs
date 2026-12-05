// GDI 小工具：截屏垫底、鼠标指针形状提取
using System.Runtime.InteropServices;

namespace LumeSpatial.App.Render;

static unsafe class GdiNative
{
    [StructLayout(LayoutKind.Sequential)]
    public struct BITMAPINFOHEADER
    {
        public int biSize, biWidth, biHeight;
        public short biPlanes, biBitCount;
        public int biCompression, biSizeImage, biXPelsPerMeter, biYPelsPerMeter, biClrUsed, biClrImportant;
    }

    [DllImport("gdi32")] public static extern IntPtr CreateCompatibleDC(IntPtr hdc);
    [DllImport("gdi32")] public static extern bool DeleteDC(IntPtr hdc);
    [DllImport("gdi32")] public static extern IntPtr CreateDIBSection(IntPtr hdc, ref BITMAPINFOHEADER bmi, uint usage, out IntPtr bits, IntPtr section, uint offset);
    [DllImport("gdi32")] public static extern IntPtr SelectObject(IntPtr hdc, IntPtr obj);
    [DllImport("gdi32")] public static extern bool DeleteObject(IntPtr obj);
    [DllImport("gdi32")] public static extern bool BitBlt(IntPtr dst, int x, int y, int w, int h, IntPtr src, int sx, int sy, uint rop);
    [DllImport("user32")] public static extern IntPtr GetDC(IntPtr hwnd);
    [DllImport("user32")] public static extern int ReleaseDC(IntPtr hwnd, IntPtr hdc);
    [DllImport("user32")] public static extern bool DrawIconEx(IntPtr hdc, int x, int y, IntPtr icon, int w, int h, uint step, IntPtr brush, uint flags);

    [StructLayout(LayoutKind.Sequential)]
    public struct ICONINFO { public bool fIcon; public int xHotspot, yHotspot; public IntPtr hbmMask, hbmColor; }
    [DllImport("user32")] public static extern bool GetIconInfo(IntPtr icon, out ICONINFO info);

    [StructLayout(LayoutKind.Sequential)]
    public struct CURSORINFO { public int cbSize, flags; public IntPtr hCursor; public LumeSpatial.Core.Native.POINT pt; }
    [DllImport("user32")] public static extern bool GetCursorInfo(ref CURSORINFO ci);

    /// <summary>建一张自上而下的 32 位 DIB，返回 (dc, bitmap, 像素指针)</summary>
    public static (IntPtr dc, IntPtr bmp, IntPtr bits) Dib(int w, int h)
    {
        var dc = CreateCompatibleDC(IntPtr.Zero);
        var bmi = new BITMAPINFOHEADER { biSize = sizeof(BITMAPINFOHEADER), biWidth = w, biHeight = -h, biPlanes = 1, biBitCount = 32 };
        var bmp = CreateDIBSection(dc, ref bmi, 0, out var bits, IntPtr.Zero, 0);
        SelectObject(dc, bmp);
        return (dc, bmp, bits);
    }

    public static void Free((IntPtr dc, IntPtr bmp, IntPtr bits) d)
    {
        DeleteDC(d.dc);
        DeleteObject(d.bmp);
    }
}

static class GdiGrab
{
    /// <summary>截桌面一块区域，返回 BGRA（alpha 置 255）</summary>
    public static unsafe byte[]? Grab(int x, int y, int w, int h)
    {
        var screen = GdiNative.GetDC(IntPtr.Zero);
        var d = GdiNative.Dib(w, h);
        try
        {
            if (!GdiNative.BitBlt(d.dc, 0, 0, w, h, screen, x, y, 0x00CC0020 | 0x40000000)) return null;   // SRCCOPY | CAPTUREBLT
            var px = new byte[w * h * 4];
            Marshal.Copy(d.bits, px, 0, px.Length);
            for (int i = 3; i < px.Length; i += 4) px[i] = 255;
            return px;
        }
        finally
        {
            GdiNative.Free(d);
            GdiNative.ReleaseDC(IntPtr.Zero, screen);
        }
    }
}

/// <summary>指针形状：预乘 BGRA + 反色掩码（文本 I 形光标等 XOR 指针）</summary>
public sealed record CursorShape(byte[] Bgra, byte[]? InvertMask, int W, int H, int HotX, int HotY);

/// <summary>读取系统鼠标指针位置与形状。捕获画面不含指针，必须自绘。移植自测试版 cursor_overlay.py：
/// 把指针分别画在黑底、白底上比较 —— 相同 = 不透明；黑底白、白底黑 = 反色；其余 alpha = 255 −（白底 − 黑底）</summary>
public sealed class CursorSource
{
    const int Box = 96;    // 提取画布边长（覆盖 200% 缩放下的大号指针）
    readonly Dictionary<IntPtr, CursorShape?> _cache = new();

    public (int x, int y, IntPtr handle, CursorShape shape)? Get()
    {
        var ci = new GdiNative.CURSORINFO { cbSize = Marshal.SizeOf<GdiNative.CURSORINFO>() };
        if (!GdiNative.GetCursorInfo(ref ci) || (ci.flags & 1) == 0 || ci.hCursor == IntPtr.Zero) return null;
        if (!_cache.TryGetValue(ci.hCursor, out var shape))
            _cache[ci.hCursor] = shape = Extract(ci.hCursor);
        return shape == null ? null : (ci.pt.X, ci.pt.Y, ci.hCursor, shape);
    }

    static unsafe byte[] RenderOn(IntPtr cur, byte bg)
    {
        var d = GdiNative.Dib(Box, Box);
        try
        {
            new Span<byte>((void*)d.bits, Box * Box * 4).Fill(bg);
            GdiNative.DrawIconEx(d.dc, 0, 0, cur, 0, 0, 0, IntPtr.Zero, 3);     // DI_NORMAL
            var px = new byte[Box * Box * 4];
            Marshal.Copy(d.bits, px, 0, px.Length);
            return px;
        }
        finally { GdiNative.Free(d); }
    }

    static CursorShape? Extract(IntPtr cur)
    {
        if (!GdiNative.GetIconInfo(cur, out var ii)) return null;
        if (ii.hbmMask != IntPtr.Zero) GdiNative.DeleteObject(ii.hbmMask);
        if (ii.hbmColor != IntPtr.Zero) GdiNative.DeleteObject(ii.hbmColor);
        var blk = RenderOn(cur, 0x00);
        var wht = RenderOn(cur, 0xFF);
        var outPx = new byte[Box * Box * 4];
        var inv = new bool[Box * Box];
        int maxX = -1, maxY = -1;
        bool anyInv = false;
        for (int i = 0; i < Box * Box; i++)
        {
            int o = i * 4;
            int bmin = Math.Min(blk[o], Math.Min(blk[o + 1], blk[o + 2]));
            int wmax = Math.Max(wht[o], Math.Max(wht[o + 1], wht[o + 2]));
            bool isInv = bmin > 200 && wmax < 55;
            int diff = Math.Max(wht[o] - blk[o], Math.Max(wht[o + 1] - blk[o + 1], wht[o + 2] - blk[o + 2]));
            int a = isInv ? 0 : Math.Clamp(255 - diff, 0, 255);
            if (a > 0) { outPx[o] = blk[o]; outPx[o + 1] = blk[o + 1]; outPx[o + 2] = blk[o + 2]; outPx[o + 3] = (byte)a; }   // 黑底结果 = 预乘颜色
            inv[i] = isInv;
            if (isInv) anyInv = true;
            if (a > 0 || isInv) { maxX = Math.Max(maxX, i % Box); maxY = Math.Max(maxY, i / Box); }
        }
        if (maxX < 0) return null;
        int w = maxX + 1, h = maxY + 1;                  // 从 (0,0) 裁到包围盒右下角，热点坐标不变
        var bgra = new byte[w * h * 4];
        byte[]? mask = anyInv ? new byte[w * h * 4] : null;
        for (int y = 0; y < h; y++)
        {
            Buffer.BlockCopy(outPx, y * Box * 4, bgra, y * w * 4, w * 4);
            if (mask != null)
                for (int x = 0; x < w; x++)
                    if (inv[y * Box + x]) mask.AsSpan((y * w + x) * 4, 4).Fill(255);
        }
        return new CursorShape(bgra, mask, w, h, ii.xHotspot, ii.yHotspot);
    }
}
