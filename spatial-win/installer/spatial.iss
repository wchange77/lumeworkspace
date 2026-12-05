; LumeSpatial 正式版安装包（Inno Setup 6）
; 编译：installer\build.ps1（先自包含发布程序，再调 ISCC）
; 产物：发布\LumeSpatial_安装包_v<版本>.exe —— 一个文件，含程序（自带 .NET 运行时）+ 虚拟显示器驱动
; 安装要管理员一次（装驱动、写 Program Files）；之后 LumeSpatial 用普通权限运行，开关虚拟屏走计划任务，不再弹 UAC
; 【交接 KI-01】安装包和程序都没有代码签名：Windows 11 开着"智能应用控制"的电脑直接拦，没有"仍要运行"。
; 买到公司 OV/EV 证书后，用 SignTool 给 LumeSpatial.exe、全部 dll、payload\*.ps1 和最终安装包签名（可在 [Setup] 加 SignTool=）
; 版本号：只改 src\LumeSpatial.App\LumeSpatial.App.csproj 的 <Version>，build.ps1 会读它传进来；下面的默认值只在直接用 ISCC 编译时生效

#ifndef AppVersion
  #define AppVersion "1.0.8"
#endif
#ifndef PublishDir
  #define PublishDir "..\发布\v" + AppVersion
#endif

[Setup]
AppId={{6B0E1F3A-8C51-4E8B-9D27-1F4C5A3E7B10}
AppName=LumeSpatial
AppVersion={#AppVersion}
AppVerName=LumeSpatial {#AppVersion}
AppPublisher=LumeSpatial
DefaultDirName={autopf}\LumeSpatial
DefaultGroupName=LumeSpatial
DisableProgramGroupPage=yes
PrivilegesRequired=admin
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.19041
OutputDir=..\发布
OutputBaseFilename=LumeSpatial_安装包_v{#AppVersion}
SetupIconFile=..\src\LumeSpatial.App\Assets\spatial.ico
UninstallDisplayIcon={app}\LumeSpatial.exe
UninstallDisplayName=LumeSpatial {#AppVersion}
Compression=lzma2/ultra64
SolidCompression=yes
WizardStyle=modern
CloseApplications=no
LicenseFile=payload\THIRD_PARTY_NOTICES.txt

[Languages]
Name: "chs"; MessagesFile: "ChineseSimplified.isl"

[Tasks]
Name: "desktopicon"; Description: "在桌面创建图标"; GroupDescription: "其他："

[Files]
Source: "{#PublishDir}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs
Source: "payload\*"; DestDir: "{app}\setup"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{group}\LumeSpatial"; Filename: "{app}\LumeSpatial.exe"
Name: "{group}\LumeSpatial 电脑检查"; Filename: "{app}\LumeSpatial.exe"; Parameters: "--doctor"
Name: "{group}\卸载 LumeSpatial"; Filename: "{uninstallexe}"
Name: "{autodesktop}\LumeSpatial"; Filename: "{app}\LumeSpatial.exe"; Tasks: desktopicon

[Run]
; 驱动安装在下面 [Code] 的 CurStepChanged 里执行并检查退出码（v1.0.6 修 KI-06：原来放在这里，失败也显示"完成"）
Filename: "{app}\LumeSpatial.exe"; Description: "现在打开 LumeSpatial"; Flags: nowait postinstall skipifsilent runasoriginaluser
; 静默安装（LumeSpatial 一键更新用 /SILENT 调起）装完自动重开 LumeSpatial。用 postinstall 保证在 ssPostInstall（装驱动）之后执行；非静默时 Check 不通过、不显示
Filename: "{app}\LumeSpatial.exe"; Flags: nowait postinstall runasoriginaluser; Check: WizardSilent

[UninstallRun]
; 顺序：结束 LumeSpatial → 用 LumeSpatial 自己恢复显示设置、关虚拟屏 → 删驱动（只删本安装包装的）
; 【交接 KI-07】卸载程序以管理员运行，--restore 读的是"运行卸载程序的账号"的 %LOCALAPPDATA%\LumeSpatial\data\display_backup.json；
; 普通用户输入另一个管理员账号密码卸载时读不到真正用户的备份（LumeSpatial 下次启动会自己恢复，但那时已卸载）。
Filename: "taskkill.exe"; Parameters: "/f /im LumeSpatial.exe"; Flags: runhidden; RunOnceId: "KillSpatial"
Filename: "{app}\LumeSpatial.exe"; Parameters: "--restore"; Flags: runhidden waituntilterminated; RunOnceId: "Restore"
Filename: "powershell.exe"; Parameters: "-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File ""{app}\setup\uninstall_driver.ps1"""; \
  Flags: runhidden waituntilterminated; RunOnceId: "RemoveDriver"

[UninstallDelete]
Type: filesandordirs; Name: "{app}\setup"

[Registry]
; 开机自启是 LumeSpatial 自己写的 HKCU Run，卸载时一并删掉（只能删当前用户的）
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueName: "LumeSpatial"; Flags: uninsdeletevalue dontcreatekey

[Code]
// 升级安装：先结束正在运行的旧版 LumeSpatial，并用旧版把显示设置恢复、虚拟屏关掉，再覆盖文件
function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  Code: Integer;
begin
  Result := '';
  Exec('taskkill.exe', '/f /im LumeSpatial.exe', '', SW_HIDE, ewWaitUntilTerminated, Code);
  if FileExists(ExpandConstant('{app}\LumeSpatial.exe')) then
    ExecAsOriginalUser(ExpandConstant('{app}\LumeSpatial.exe'), '--restore', '', SW_HIDE, ewWaitUntilTerminated, Code);
end;

// 文件复制完后装驱动 + 开关任务，检查退出码（install_driver.ps1：0 成功 / 10 装驱动失败 / 11 其他错误）
procedure CurStepChanged(CurStep: TSetupStep);
var
  Code: Integer;
begin
  if CurStep <> ssPostInstall then Exit;
  WizardForm.StatusLabel.Caption := '正在安装虚拟显示器驱动（约 10–30 秒）…';
  if not Exec('powershell.exe',
      '-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File "' + ExpandConstant('{app}\setup\install_driver.ps1') + '"',
      '', SW_HIDE, ewWaitUntilTerminated, Code) then
    Code := -1;
  Log('install_driver.ps1 退出码 ' + IntToStr(Code));
  if Code = 3010 then
    SuppressibleMsgBox('虚拟显示器驱动已装好，需要重启电脑才能生效。请重启后再打开 LumeSpatial。', mbInformation, MB_OK, IDOK)
  else if Code <> 0 then
    SuppressibleMsgBox('虚拟显示器驱动没有装好（错误码 ' + IntToStr(Code) + '）。' + #13#10#13#10 +
      'LumeSpatial 可以打开，但眼镜里不会多出屏幕。请重新运行安装程序；' +
      '仍然不行，请把 C:\ProgramData\LumeSpatial-Setup.log 发给客服。', mbError, MB_OK, IDOK);
end;
