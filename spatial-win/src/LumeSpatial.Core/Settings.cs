// 设置（持久化到 %APPDATA%\LumeSpatial\settings.json）：与产品定义第四、五节一致
// JSON 键名为 camelCase（如 gapPx、edgeMarginPx、driftDegPerSec），枚举存字符串；文件缺字段时取下面的默认值。
// 新增字段只需加属性 + 默认值，旧版设置文件可直接读（不做版本迁移）。保存走"写临时文件再替换"，防止写一半断电。
using System.Text.Json;
using System.Text.Json.Serialization;

namespace LumeSpatial.Core;

public enum LaptopMode { Same, Off }    // 电脑屏幕：和主屏一样 / 关闭（省电）

public sealed class Settings
{
    // ---- 面板 / 引导 ----
    public int Count { get; set; } = 0;                 // 0 = 还没选（按推荐值）
    public Side Side { get; set; } = Side.Right;
    public Fix1 Fix1 { get; set; } = Fix1.Space;
    public LaptopMode Laptop { get; set; } = LaptopMode.Same;
    public bool AutoStart { get; set; } = true;
    public bool AutoExt { get; set; } = true;           // 插上眼镜就开启扩展屏
    public bool Onboarded { get; set; } = false;

    // ---- 调校（面板上没有，配置文件里可改） ----
    public int ScalePercent { get; set; } = 125;         // 主屏/副屏的 Windows 缩放
    public double GainScale { get; set; } = 1.0;        // 转头灵敏度倍率
    public int GapPx { get; set; } = 0;                  // 相邻两屏之间的黑缝（0 = 连在一起；Mac 版 40）
    public int EdgeMarginPx { get; set; } = 0;          // 多屏时最左/最右屏外留多宽的黑边（0 = 转到头画面停住；Mac 版是 1960）
    public double DeadzoneDeg { get; set; } = 1.0;      // 死区：戴着不动头也会自然晃约 1°，太小画面会抖（Mac v0.3 起；测试版 0.05°）
    public double DriftDegPerSec { get; set; } = 0.6;   // 消漂移：头基本不动时比这慢的转动当漂移吸收掉（0 = 关）
    public double FilterMinCutoff { get; set; } = 0.4;  // 1€ 滤波
    public double FilterBeta { get; set; } = 0.08;
    public bool VSync { get; set; } = false;            // 交换是否等垂直同步（测试版 V0.3.14：三屏下等同步会卡 100–170ms，默认不等，自己限 60 帧）
    public string UpdateUrl { get; set; } = "";         // 自动更新的版本信息 JSON 地址（格式见 SystemInfo 自动更新一节；官网定了把默认值填这里）

    [JsonIgnore] public static readonly JsonSerializerOptions Json = new()
    {
        WriteIndented = true,
        Converters = { new JsonStringEnumConverter(JsonNamingPolicy.CamelCase) },
        PropertyNamingPolicy = JsonNamingPolicy.CamelCase,
    };

    public static Settings Load()
    {
        try
        {
            if (File.Exists(Paths.Settings))
                return JsonSerializer.Deserialize<Settings>(File.ReadAllText(Paths.Settings), Json) ?? new Settings();
        }
        catch (Exception e) { Log.Write("[设置] 读取失败，用默认值: " + e.Message); }
        return new Settings();
    }

    public void Save()
    {
        try
        {
            Directory.CreateDirectory(Paths.Config);
            var tmp = Paths.Settings + ".tmp";
            File.WriteAllText(tmp, JsonSerializer.Serialize(this, Json));
            File.Move(tmp, Paths.Settings, true);
        }
        catch (Exception e) { Log.Write("[设置] 保存失败: " + e.Message); }
    }
}
