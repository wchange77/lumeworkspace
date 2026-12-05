// D3D11 设备、着色器与画矩形的小工具。眼镜画面只画几种东西：屏幕纹理（1:1 最近邻）、指针（预乘 alpha / 反色）、文字、纯色块。
using System.Numerics;
using System.Runtime.InteropServices;
using Vortice.D3DCompiler;
using Vortice.Direct3D;
using Vortice.Direct3D11;
using Vortice.DXGI;
using Vortice.Mathematics;

namespace LumeSpatial.App.Render;

[StructLayout(LayoutKind.Sequential)]
struct DrawCB
{
    public Vector4 Dst;     // 目标矩形 NDC：x0, y0, x1, y1
    public Vector4 Uv;      // 源纹理坐标：u0, v0, u1, v1
    public Vector4 Color;   // 纯色模式的颜色（预乘）
    public int Mode;        // 0 = 采样纹理  1 = 反色掩码（a<0.5 丢弃，其余输出白，配反色混合）  2 = 纯色
    public Vector3 Pad;
}

public enum Blend { Opaque, Premultiplied, Invert }

public sealed class Gpu : IDisposable
{
    const string Hlsl = @"
cbuffer CB : register(b0) { float4 dst; float4 uv; float4 color; int mode; float3 pad; };
Texture2D tex : register(t0);
SamplerState smp : register(s0);
struct VO { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VO vs(uint id : SV_VertexID) {
    float2 c = float2(id & 1, id >> 1);
    VO o;
    o.pos = float4(lerp(dst.x, dst.z, c.x), lerp(dst.y, dst.w, c.y), 0, 1);
    o.uv = float2(lerp(uv.x, uv.z, c.x), lerp(uv.y, uv.w, c.y));
    return o;
}
float4 ps(VO i) : SV_Target {
    if (mode == 2) return color;
    float4 t = tex.Sample(smp, i.uv);
    if (mode == 1) { clip(t.a - 0.5); return float4(1, 1, 1, 1); }
    return t;
}";

    public readonly ID3D11Device Device;
    public readonly ID3D11DeviceContext Ctx;
    public readonly IDXGIAdapter1 Adapter;
    readonly ID3D11VertexShader _vs;
    readonly ID3D11PixelShader _ps;
    readonly ID3D11Buffer _cb;
    readonly ID3D11SamplerState _point, _linear;
    readonly ID3D11BlendState _opaque, _premul, _invert;
    readonly ID3D11RasterizerState _raster;
    public int W { get; private set; }
    public int H { get; private set; }

    public Gpu(IDXGIAdapter1 adapter)
    {
        Adapter = adapter;
        D3D11.D3D11CreateDevice(adapter, DriverType.Unknown, DeviceCreationFlags.BgraSupport,
            new[] { FeatureLevel.Level_11_1, FeatureLevel.Level_11_0, FeatureLevel.Level_10_1 },
            out ID3D11Device dev, out ID3D11DeviceContext ctx).CheckError();
        Device = dev!;
        Ctx = ctx!;
        var vsb = Compiler.Compile(Hlsl, "vs", "spatial.hlsl", "vs_4_0");
        var psb = Compiler.Compile(Hlsl, "ps", "spatial.hlsl", "ps_4_0");
        _vs = Device.CreateVertexShader(vsb.Span);
        _ps = Device.CreatePixelShader(psb.Span);
        _cb = Device.CreateBuffer(new BufferDescription((uint)Marshal.SizeOf<DrawCB>(), BindFlags.ConstantBuffer));
        _point = Device.CreateSamplerState(new SamplerDescription(Filter.MinMagMipPoint, TextureAddressMode.Clamp));
        _linear = Device.CreateSamplerState(new SamplerDescription(Filter.MinMagMipLinear, TextureAddressMode.Clamp));
        _opaque = Device.CreateBlendState(BlendDescription.Opaque);
        _premul = Device.CreateBlendState(BlendDescription.AlphaBlend);       // One, InvSrcAlpha = 预乘 alpha
        var inv = new BlendDescription();
        inv.RenderTarget[0] = new RenderTargetBlendDescription
        {
            BlendEnable = true,
            SourceBlend = Vortice.Direct3D11.Blend.InverseDestinationColor, DestinationBlend = Vortice.Direct3D11.Blend.Zero, BlendOperation = BlendOperation.Add,
            SourceBlendAlpha = Vortice.Direct3D11.Blend.One, DestinationBlendAlpha = Vortice.Direct3D11.Blend.Zero, BlendOperationAlpha = BlendOperation.Add,
            RenderTargetWriteMask = ColorWriteEnable.All,
        };
        _invert = Device.CreateBlendState(inv);
        _raster = Device.CreateRasterizerState(RasterizerDescription.CullNone);
    }

    /// <summary>每帧开始：设好渲染目标尺寸与管线状态</summary>
    public void Begin(ID3D11RenderTargetView rtv, int w, int h)
    {
        W = w; H = h;
        Ctx.OMSetRenderTargets(rtv);
        Ctx.RSSetViewport(new Viewport(0, 0, w, h));
        Ctx.RSSetState(_raster);
        Ctx.IASetPrimitiveTopology(PrimitiveTopology.TriangleStrip);
        Ctx.VSSetShader(_vs);
        Ctx.PSSetShader(_ps);
        Ctx.VSSetConstantBuffer(0, _cb);
        Ctx.PSSetConstantBuffer(0, _cb);
        Ctx.ClearRenderTargetView(rtv, new Color4(0, 0, 0, 1));    // BB 光学里黑 = 透明，屏间黑缝/空白处显示为"空"
    }

    void Draw(float x, float y, float w, float h, Vector4 uv, Vector4 color, int mode, ID3D11ShaderResourceView? srv, Blend blend, bool linear)
    {
        var cb = new DrawCB
        {
            Dst = new Vector4(x / W * 2 - 1, 1 - y / H * 2, (x + w) / W * 2 - 1, 1 - (y + h) / H * 2),
            Uv = uv, Color = color, Mode = mode,
        };
        Ctx.UpdateSubresource(in cb, _cb);
        Ctx.OMSetBlendState(blend switch { Blend.Opaque => _opaque, Blend.Premultiplied => _premul, _ => _invert });
        Ctx.PSSetSampler(0, linear ? _linear : _point);
        if (srv != null) Ctx.PSSetShaderResource(0, srv);
        Ctx.Draw(4, 0);
    }

    /// <summary>画整张纹理到 (x,y,w,h) 像素矩形</summary>
    public void Quad(ID3D11ShaderResourceView srv, float x, float y, float w, float h, Blend blend = Blend.Opaque, bool linear = false) =>
        Draw(x, y, w, h, new Vector4(0, 0, 1, 1), default, 0, srv, blend, linear);

    public void InvertMask(ID3D11ShaderResourceView srv, float x, float y, float w, float h) =>
        Draw(x, y, w, h, new Vector4(0, 0, 1, 1), default, 1, srv, Blend.Invert, false);

    /// <summary>纯色矩形（预乘颜色）。目前没有调用方，留作画边框/遮罩用</summary>
    public void Fill(float x, float y, float w, float h, Vector4 premulColor) =>
        Draw(x, y, w, h, default, premulColor, 2, null, Blend.Premultiplied, false);

    /// <summary>建一张 BGRA 纹理（可选初始数据，预乘 alpha）</summary>
    public (ID3D11Texture2D tex, ID3D11ShaderResourceView srv) CreateTexture(int w, int h, byte[]? bgra = null, bool renderTarget = false)
    {
        var desc = new Texture2DDescription
        {
            Width = (uint)w, Height = (uint)h, MipLevels = 1, ArraySize = 1, Format = Format.B8G8R8A8_UNorm,
            SampleDescription = new SampleDescription(1, 0), Usage = ResourceUsage.Default,
            BindFlags = BindFlags.ShaderResource | (renderTarget ? BindFlags.RenderTarget : 0),
        };
        ID3D11Texture2D tex;
        if (bgra != null)
        {
            unsafe
            {
                fixed (byte* p = bgra)
                    tex = Device.CreateTexture2D(desc, new[] { new SubresourceData((nint)p, (uint)w * 4) });
            }
        }
        else tex = Device.CreateTexture2D(desc);
        return (tex, Device.CreateShaderResourceView(tex));
    }

    public void Dispose()
    {
        _raster.Dispose(); _invert.Dispose(); _premul.Dispose(); _opaque.Dispose();
        _linear.Dispose(); _point.Dispose(); _cb.Dispose(); _ps.Dispose(); _vs.Dispose();
        Ctx.ClearState(); Ctx.Flush(); Ctx.Dispose(); Device.Dispose();
    }
}
