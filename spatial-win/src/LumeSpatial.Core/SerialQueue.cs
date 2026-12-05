// 单线程命令队列（主控线程用）。v1.0.7 从 Engine 拆出来，这样"退出"的顺序可以用单元测试验证。
// 关键规则：Close 之后，排在收尾动作后面的命令一律不执行。
// 原来用 BlockingCollection.CompleteAdding：它仍会把已排队的命令全部执行完 → 退出恢复显示后，排队的巡检又把扩展屏打开，
// 进程随后结束，显示停留在被改过的状态（v1.0.1～v1.0.5 的日志里每次退出都这样）。
using System.Collections.Concurrent;

namespace LumeSpatial.Core;

public sealed class SerialQueue
{
    readonly BlockingCollection<Action> _queue = new();
    int _closing;
    volatile bool _finished;

    /// <param name="run">执行一条命令（调用方在这里捕获并记录异常）</param>
    public SerialQueue(string threadName, Action<Action> run)
    {
        var t = new Thread(() =>
        {
            foreach (var a in _queue.GetConsumingEnumerable())
            {
                run(a);
                if (_finished) break;
            }
        }) { IsBackground = true, Name = threadName };
        t.Start();
    }

    /// <summary>已开始关闭：排在收尾动作前面、还没执行的命令应该跳过会打开东西的操作</summary>
    public bool Closing => Volatile.Read(ref _closing) != 0;

    public void Post(Action a)
    {
        if (Closing) return;
        try { _queue.Add(a); }
        catch (InvalidOperationException) { }    // 查和加之间刚好关闭 → 丢掉
    }

    /// <summary>开始关闭：之后的 Post 全部丢弃；前面已排队的命令执行完后执行 final，然后线程结束。只有第一次调用有效</summary>
    public void Close(Action final)
    {
        if (Interlocked.Exchange(ref _closing, 1) != 0) return;
        _queue.Add(() => { try { final(); } finally { _finished = true; } });
        _queue.CompleteAdding();
    }
}

/// <summary>等待另一个进程结束（崩溃守护用）</summary>
public static class ProcessWatch
{
    /// <summary>等 pid 结束并返回退出码；进程已经不在或读不到退出码时返回 null。
    /// 必须在进程结束前先拿到句柄：不拿的话 Process.ExitCode 必抛 InvalidOperationException（v1.0.0～v1.0.6 的守护因此从没恢复成功过）</summary>
    public static int? WaitForExit(int pid)
    {
        System.Diagnostics.Process p;
        try { p = System.Diagnostics.Process.GetProcessById(pid); }
        catch (ArgumentException) { return null; }
        using (p)
        {
            try
            {
                _ = p.SafeHandle;
                p.WaitForExit();
                return p.ExitCode;
            }
            catch (InvalidOperationException) { return null; }   // 刚好已经结束
        }
    }
}

/// <summary>更新相关地址的安全规则。安装包会以管理员身份运行，SHA-256 又和地址来自同一个 JSON，所以地址必须是 HTTPS（本机回环仅供测试）</summary>
public static class UpdateUrls
{
    public static bool IsAllowed(string? url)
    {
        if (!Uri.TryCreate(url, UriKind.Absolute, out var u)) return false;
        return u.Scheme == Uri.UriSchemeHttps || (u.Scheme == Uri.UriSchemeHttp && u.IsLoopback);
    }
}
