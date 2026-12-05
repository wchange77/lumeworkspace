// SPDX-License-Identifier: GPL-3.0-only
// 眼镜硬件标识（USB HID 的 VID/PID、接口号，显示器 EDID 硬件 ID）不写进开源代码，运行时从外部配置读取
// （与 docs/CONTRACTS.md、docs/BRINGUP_GUIDE.md 的硬件保密边界一致）。
// 查找顺序：程序目录\glasses.local.json → %APPDATA%\LumeSpatial\glasses.local.json。格式见 spatial-win/glasses.profile.example.json。
// 找不到配置时：不识别任何眼镜，转头传感器报"缺少眼镜配置"，其余功能照常。
using System.Text.Json;

namespace LumeSpatial.Core;

public sealed record GlassesProfile(int HidVid, int HidPid, string HidInterface, string[] DisplayIds,
                                    Dictionary<string, string> DisplayNames, string? Source)
{
    public const string FileName = "glasses.local.json";

    public static readonly GlassesProfile Empty = new(0, 0, "", [], new(), null);

    static GlassesProfile? _current;
    /// <summary>当前配置。第一次读取时加载；测试可直接赋值</summary>
    public static GlassesProfile Current
    {
        get => _current ??= Load();
        set => _current = value;
    }

    public bool HasHid => HidVid != 0 && HidPid != 0;
    public bool IsGlassesId(string hwid) => DisplayIds.Contains(hwid, StringComparer.OrdinalIgnoreCase);
    public string DisplayName(string hwid) => DisplayNames.TryGetValue(hwid, out var n) ? n : hwid;
    /// <summary>界面上列出的支持型号（取配置里的显示名称；产品型号不写进开源代码）</summary>
    public string[] SupportedModels => DisplayNames.Values.Distinct().ToArray();
    public string SupportedText => SupportedModels.Length == 0 ? "（未配置眼镜型号）" : string.Join("、", SupportedModels);

    public static GlassesProfile Load()
    {
        foreach (var dir in new[] { AppContext.BaseDirectory, Paths.Config })
        {
            var f = Path.Combine(dir, FileName);
            if (!File.Exists(f)) continue;
            try { return Parse(File.ReadAllText(f), f); }
            catch (Exception e) { Log.Write($"[眼镜配置] {f} 读取失败: {e.Message}"); }
        }
        Log.Write($"[眼镜配置] 没找到 {FileName}，不识别眼镜");
        return Empty;
    }

    /// <summary>JSON：{"hidVid":"0x1234","hidPid":"0x5678","hidInterface":"mi_00","displayIds":["ABC0001"],"displayNames":{"ABC0001":"眼镜"}}</summary>
    public static GlassesProfile Parse(string json, string? source = null)
    {
        using var doc = JsonDocument.Parse(json);
        var r = doc.RootElement;
        static int Hex(JsonElement e) => e.ValueKind == JsonValueKind.Number ? e.GetInt32()
            : Convert.ToInt32(e.GetString()!.Replace("0x", "", StringComparison.OrdinalIgnoreCase), 16);
        int vid = r.TryGetProperty("hidVid", out var v) ? Hex(v) : 0;
        int pid = r.TryGetProperty("hidPid", out var p) ? Hex(p) : 0;
        string mi = r.TryGetProperty("hidInterface", out var m) ? m.GetString() ?? "" : "";
        var ids = r.TryGetProperty("displayIds", out var d) ? d.EnumerateArray().Select(x => x.GetString()!.ToUpperInvariant()).ToArray() : [];
        var names = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        if (r.TryGetProperty("displayNames", out var n))
            foreach (var kv in n.EnumerateObject()) names[kv.Name] = kv.Value.GetString() ?? kv.Name;
        return new GlassesProfile(vid, pid, mi, ids, names, source);
    }
}
