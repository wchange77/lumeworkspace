# 创建 / 删除根枚举设备（替代 devcon.exe：devcon 属微软 WDK 二进制，不可再分发 —— V0.3.10）
# 用法（管理员）：. .\vdd_devnode.ps1 ;  Install-RootDevice <inf 路径> 'Root\MttVDD'  → 0 成功 / 1 成功但需重启
# 做法与 devcon install 相同：SetupDiCreateDeviceInfo → 写 HardwareID → DIF_REGISTERDEVICE → UpdateDriverForPlugAndPlayDevices
# C# 由 Windows 自带的 .NET Framework 编译器在运行时编译（Add-Type），无额外文件
$src = @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Text;

public static class SpatialDevNode {
    [StructLayout(LayoutKind.Sequential)]
    struct SP_DEVINFO_DATA { public uint cbSize; public Guid ClassGuid; public uint DevInst; public IntPtr Reserved; }

    [DllImport("setupapi.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern bool SetupDiGetINFClassW(string inf, out Guid classGuid, StringBuilder className, int size, out int required);
    [DllImport("setupapi.dll", SetLastError = true)]
    static extern IntPtr SetupDiCreateDeviceInfoList(ref Guid classGuid, IntPtr hwnd);
    [DllImport("setupapi.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern bool SetupDiCreateDeviceInfoW(IntPtr set, string name, ref Guid classGuid, string desc, IntPtr hwnd, uint flags, ref SP_DEVINFO_DATA data);
    [DllImport("setupapi.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern bool SetupDiSetDeviceRegistryPropertyW(IntPtr set, ref SP_DEVINFO_DATA data, uint prop, byte[] buf, uint size);
    [DllImport("setupapi.dll", SetLastError = true)]
    static extern bool SetupDiCallClassInstaller(uint fn, IntPtr set, ref SP_DEVINFO_DATA data);
    [DllImport("setupapi.dll", SetLastError = true)]
    static extern bool SetupDiDestroyDeviceInfoList(IntPtr set);
    [DllImport("newdev.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern bool UpdateDriverForPlugAndPlayDevicesW(IntPtr hwnd, string hwid, string inf, uint flags, out bool reboot);

    const uint DICD_GENERATE_ID = 1, SPDRP_HARDWAREID = 1, DIF_REGISTERDEVICE = 0x19, DIF_REMOVE = 5, INSTALLFLAG_FORCE = 1;
    static readonly IntPtr INVALID = new IntPtr(-1);

    static Exception Err(string step) {
        int code = Marshal.GetLastWin32Error();
        return new Win32Exception(code, step + " 失败（错误 " + code + "：" + new Win32Exception(code).Message + "）");
    }

    // 返回 0 = 成功，1 = 成功但需要重启（与 devcon 的退出码一致）
    public static int Install(string inf, string hwid) {
        Guid cls; var name = new StringBuilder(64); int req;
        if (!SetupDiGetINFClassW(inf, out cls, name, name.Capacity, out req)) throw Err("SetupDiGetINFClass");
        IntPtr set = SetupDiCreateDeviceInfoList(ref cls, IntPtr.Zero);
        if (set == INVALID) throw Err("SetupDiCreateDeviceInfoList");
        var d = new SP_DEVINFO_DATA(); d.cbSize = (uint)Marshal.SizeOf(typeof(SP_DEVINFO_DATA));
        bool registered = false;
        try {
            if (!SetupDiCreateDeviceInfoW(set, name.ToString(), ref cls, null, IntPtr.Zero, DICD_GENERATE_ID, ref d)) throw Err("SetupDiCreateDeviceInfo");
            byte[] ids = Encoding.Unicode.GetBytes(hwid + "\0\0");      // REG_MULTI_SZ
            if (!SetupDiSetDeviceRegistryPropertyW(set, ref d, SPDRP_HARDWAREID, ids, (uint)ids.Length)) throw Err("SetupDiSetDeviceRegistryProperty");
            if (!SetupDiCallClassInstaller(DIF_REGISTERDEVICE, set, ref d)) throw Err("DIF_REGISTERDEVICE");
            registered = true;
            bool reboot;
            if (!UpdateDriverForPlugAndPlayDevicesW(IntPtr.Zero, hwid, inf, INSTALLFLAG_FORCE, out reboot)) throw Err("UpdateDriverForPlugAndPlayDevices");
            return reboot ? 1 : 0;
        } catch {
            if (registered) SetupDiCallClassInstaller(DIF_REMOVE, set, ref d);    // 装驱动失败 → 删掉刚建的空设备，免得留下"未知设备"
            throw;
        } finally {
            SetupDiDestroyDeviceInfoList(set);
        }
    }
}
'@
if (-not ('SpatialDevNode' -as [type])) { Add-Type -TypeDefinition $src -Language CSharp }

function Install-RootDevice([string]$Inf, [string]$HardwareId) {
    return [SpatialDevNode]::Install((Resolve-Path $Inf).Path, $HardwareId)
}
