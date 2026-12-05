// 全局快捷键 Ctrl+Alt+R / = / − / L：轮询按键状态（测试版实测 RegisterHotKey 在线程上注册不可靠；Ctrl+Alt+D 被显示驱动占用，避开）。
// 与焦点无关；回调在界面线程上执行。
// 【交接 KI-11】轮询不"占用"按键：别的程序同样用 Ctrl+Alt+R 等时两边都会响应；快捷键也还不能自定义（产品定义 5.5 说以后考虑）。
using System.Windows;
using LumeSpatial.Core;

namespace LumeSpatial.App;

public static class Hotkeys
{
    static Thread? _thread;
    static volatile bool _stop;
    const int VK_CONTROL = 0x11, VK_MENU = 0x12;
    static readonly (string name, int[] vks)[] Keys =
    {
        ("R", new[] { 0x52 }),
        ("=", new[] { 0xBB, 0x6B }),          // 主键盘 = / 小键盘 +
        ("-", new[] { 0xBD, 0x6D }),          // 主键盘 - / 小键盘 -
        ("L", new[] { 0x4C }),
    };

    static bool Down(int vk) => (Native.GetAsyncKeyState(vk) & 0x8000) != 0;

    public static void Start(Action<string> onKey)
    {
        _thread = new Thread(() =>
        {
            var prev = new HashSet<string>();
            while (!_stop)
            {
                Thread.Sleep(30);
                if (!(Down(VK_CONTROL) && Down(VK_MENU))) { prev.Clear(); continue; }
                var now = Keys.Where(k => k.vks.Any(Down)).Select(k => k.name).ToHashSet();
                foreach (var k in now.Except(prev))
                    Application.Current?.Dispatcher.BeginInvoke(() => onKey(k));
                prev = now;
            }
        }) { IsBackground = true, Name = "LumeSpatial 快捷键" };
        _thread.Start();
    }

    public static void Stop() => _stop = true;
}
