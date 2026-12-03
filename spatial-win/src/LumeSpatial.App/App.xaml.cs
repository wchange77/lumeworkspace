// LumeSpatial Windows 版入口：托盘常驻。命令行：
//   （无参数 / --autostart）  正常启动：单实例 → 恢复上次残留 → 起守护进程 → Controller
//   --guard <pid>            崩溃守护（无界面）：等主进程结束，显示没恢复就替它恢复
//   --restore                安装/卸载程序调用：恢复显示设置、关虚拟屏后退出
//   --snapshot <目录>         把界面各状态画成 PNG（验收用，不动显示设置）
//   --doctor [目录]           电脑检查：只读，写一份体检报告（v1.0.8）
using System.Windows;
using LumeSpatial.Core;

namespace LumeSpatial.App;

public partial class App : Application
{
    Mutex? _single;
    Controller? _c;

    protected override void OnStartup(StartupEventArgs e)
    {
        base.OnStartup(e);
        if (e.Args.Length == 2 && e.Args[0] == "--guard" && int.TryParse(e.Args[1], out int pid))
        {
            SystemInfo.RunGuard(pid);
            Shutdown();
            return;
        }
        if (e.Args.Length == 1 && e.Args[0] == "--restore")
        {
            // 安装/卸载程序用：先结束 LumeSpatial，再调这个把显示设置恢复、虚拟屏关掉
            try { if (DisplayTopology.HasBackup) DisplayTopology.Restore(); } catch (Exception ex) { Log.Write("[恢复] 失败: " + ex.Message); }
            try { if (Vdd.PowerTasksAvailable()) Vdd.Off(); } catch { }
            Environment.Exit(0);
            return;
        }
        if (e.Args.Length == 2 && e.Args[0] == "--snapshot")
        {
            try { UI.UiSnapshot.Run(e.Args[1]); }
            catch (Exception ex) { File.WriteAllText(System.IO.Path.Combine(e.Args[1], "error.txt"), ex.ToString()); }
            Environment.Exit(0);
            return;
        }
        if (e.Args.Length >= 1 && e.Args[0] == "--doctor")
        {
            // 电脑检查（只读）：--doctor 写到桌面并打开报告；--doctor <目录> 只写文件（脚本用）
            try
            {
                var dir = e.Args.Length >= 2 ? e.Args[1] : Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory);
                var txt = DoctorRunner.WriteReport(dir, Controller.Version);
                if (e.Args.Length == 1) System.Diagnostics.Process.Start(new System.Diagnostics.ProcessStartInfo(txt) { UseShellExecute = true });
            }
            catch (Exception ex) { Log.Write("[检查] 失败: " + ex); }
            Environment.Exit(0);
            return;
        }
        _single = new Mutex(true, @"Local\LumeSpatial-Windows", out bool first);
        if (!first)
        {
            // 已经在运行：不再开第二个（托盘里已有图标）
            Shutdown();
            return;
        }
        Log.Prune();
        DispatcherUnhandledException += (_, ev) => { Log.Write("[界面] 未处理异常: " + ev.Exception); ev.Handled = true; };
        AppDomain.CurrentDomain.UnhandledException += (_, ev) => Log.Write("[进程] 未处理异常: " + ev.ExceptionObject);
        if (DisplayTopology.HasBackup)
        {
            // 上次没来得及恢复（守护也没救回来）→ 先恢复；之后要开扩展屏会重新备份
            Log.Write("[启动] 发现上次未恢复的显示设置，先恢复");
            try { DisplayTopology.Restore(); } catch (Exception ex) { Log.Write("[启动] 恢复失败: " + ex.Message); }
        }
        SystemInfo.StartGuard();
        _c = new Controller();
        _c.Start();
    }

    protected override void OnExit(ExitEventArgs e)
    {
        _single?.Dispose();
        base.OnExit(e);
    }
}
