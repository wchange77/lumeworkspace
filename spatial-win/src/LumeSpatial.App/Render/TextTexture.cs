// 眼镜里的文字提示（回正、加减屏、转头数据断了……）：GDI+ 画到预乘 alpha 位图 → 纹理
using System.Drawing;
using System.Drawing.Drawing2D;
using System.Drawing.Imaging;
using System.Drawing.Text;
using Vortice.Direct3D11;

namespace LumeSpatial.App.Render;

public sealed class TextTexture : IDisposable
{
    readonly Gpu _gpu;
    readonly float _size;
    string? _text;
    ID3D11Texture2D? _tex;
    public ID3D11ShaderResourceView? Srv { get; private set; }
    public int W { get; private set; }
    public int H { get; private set; }

    public TextTexture(Gpu gpu, float size = 26) { _gpu = gpu; _size = size; }

    public void Set(string text)
    {
        if (text == _text) return;
        _text = text;
        Srv?.Dispose(); _tex?.Dispose();
        using var font = new Font("Microsoft YaHei UI", _size, GraphicsUnit.Pixel);
        SizeF sz;
        using (var probe = new Bitmap(1, 1))
        using (var g = Graphics.FromImage(probe))
            sz = g.MeasureString(text, font, 1700, StringFormat.GenericTypographic);
        int padX = (int)(_size * 1.1), padY = (int)(_size * 0.6);
        W = (int)Math.Ceiling(sz.Width) + padX * 2;
        H = (int)Math.Ceiling(sz.Height) + padY * 2;
        using var bmp = new Bitmap(W, H, PixelFormat.Format32bppPArgb);
        using (var g = Graphics.FromImage(bmp))
        {
            g.SmoothingMode = SmoothingMode.AntiAlias;
            g.TextRenderingHint = TextRenderingHint.AntiAliasGridFit;
            g.Clear(Color.Transparent);
            using var path = RoundRect(new RectangleF(0, 0, W - 1, H - 1), _size * 0.5f);
            using var bg = new SolidBrush(Color.FromArgb(235, 20, 22, 28));
            g.FillPath(bg, path);
            var fmt = new StringFormat(StringFormat.GenericTypographic) { Alignment = StringAlignment.Center };
            g.DrawString(text, font, Brushes.White, new RectangleF(padX, padY, W - padX * 2 + 2, H - padY * 2 + 2), fmt);
        }
        var data = bmp.LockBits(new Rectangle(0, 0, W, H), ImageLockMode.ReadOnly, PixelFormat.Format32bppPArgb);
        try
        {
            var px = new byte[W * H * 4];
            for (int y = 0; y < H; y++)
                System.Runtime.InteropServices.Marshal.Copy(data.Scan0 + y * data.Stride, px, y * W * 4, W * 4);
            (_tex, Srv) = _gpu.CreateTexture(W, H, px);
        }
        finally { bmp.UnlockBits(data); }
    }

    static GraphicsPath RoundRect(RectangleF r, float rad)
    {
        var p = new GraphicsPath();
        float d = rad * 2;
        p.AddArc(r.X, r.Y, d, d, 180, 90);
        p.AddArc(r.Right - d, r.Y, d, d, 270, 90);
        p.AddArc(r.Right - d, r.Bottom - d, d, d, 0, 90);
        p.AddArc(r.X, r.Bottom - d, d, d, 90, 90);
        p.CloseFigure();
        return p;
    }

    public void Draw(float x, float y)
    {
        if (Srv != null) _gpu.Quad(Srv, x, y, W, H, Blend.Premultiplied);
    }

    public void Dispose() { Srv?.Dispose(); _tex?.Dispose(); }
}
