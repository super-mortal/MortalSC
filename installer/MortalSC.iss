; MortalSC Windows 11 Installer Script (Inno Setup 6)
; Self-contained unpackaged WinUI 3 + VC++ CRT deployment.
; Never modifies or deletes user configuration data in %USERPROFILE%\.mortalsc.

#define MyAppName "MortalSC"
#define MyAppVersion "0.16.0"
#define MyAppPublisher "MortalSC"
#define MyAppExeName "MortalSC.exe"
#ifndef PayloadDir
  #define PayloadDir "..\build\release-payload"
#endif

[Setup]
AppId={{8E3A5C1F-4B27-4E9D-9F6A-2C8B1D7E4A93}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppVerName={#MyAppName} {#MyAppVersion}
AppPublisher={#MyAppPublisher}
DefaultDirName={autopf}\{#MyAppName}
DefaultGroupName={#MyAppName}
DisableProgramGroupPage=yes
DisableDirPage=no
AllowNoIcons=yes
PrivilegesRequired=admin
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.19041
OutputDir=..\dist
OutputBaseFilename=MortalSC-Setup-{#MyAppVersion}
SetupIconFile=..\src\app\MortalSC.ico
UninstallDisplayIcon={app}\{#MyAppExeName}
UninstallDisplayName={#MyAppName}
Compression=lzma2/normal
SolidCompression=yes
WizardStyle=modern
CloseApplications=yes
RestartApplications=no

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked

[Files]
Source: "{#PayloadDir}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{group}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"
Name: "{group}\Uninstall {#MyAppName}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"; Tasks: desktopicon

[Run]
Filename: "{app}\{#MyAppExeName}"; Description: "{cm:LaunchProgram,{#StringChange(MyAppName, '&', '&&')}}"; Flags: nowait postinstall skipifsilent

[Code]
const
  TH32CS_SNAPPROCESS = $00000002;
  INVALID_HANDLE_VALUE = $FFFFFFFF;
  PROCESS_QUERY_LIMITED_INFORMATION = $1000;
  WM_QUERYENDSESSION = $0011;
  WM_ENDSESSION = $0016;
  SMTO_ABORTIFHUNG = $0002;
  MORTALSC_TRAY_CLASS = 'MortalSC_TrayHost_Window_v1';
  MORTALSC_EXE_NAME = 'MortalSC.exe';

type
  TProcessEntry32W = record
    dwSize: DWORD;
    cntUsage: DWORD;
    th32ProcessID: DWORD;
    th32DefaultHeapID: DWORD;
    th32ModuleID: DWORD;
    cntThreads: DWORD;
    th32ParentProcessID: DWORD;
    pcPriClassBase: Longint;
    dwFlags: DWORD;
    szExeFile: array[0..259] of WideChar;
  end;

  TProcessIdList = record
    Count: Integer;
    Pids: array[0..255] of DWORD;
  end;

function CreateToolhelp32Snapshot(dwFlags, th32ProcessID: DWORD): THandle;
  external 'CreateToolhelp32Snapshot@kernel32.dll stdcall';

function Process32FirstW(hSnapshot: THandle; var lppe: TProcessEntry32W): BOOL;
  external 'Process32FirstW@kernel32.dll stdcall';

function Process32NextW(hSnapshot: THandle; var lppe: TProcessEntry32W): BOOL;
  external 'Process32NextW@kernel32.dll stdcall';

function CloseHandle(hObject: THandle): BOOL;
  external 'CloseHandle@kernel32.dll stdcall';

function OpenProcess(dwDesiredAccess: DWORD; bInheritHandle: BOOL; dwProcessId: DWORD): THandle;
  external 'OpenProcess@kernel32.dll stdcall';

function QueryFullProcessImageNameW(
  hProcess: THandle;
  dwFlags: DWORD;
  lpExeName: String;
  var lpdwSize: DWORD): BOOL;
  external 'QueryFullProcessImageNameW@kernel32.dll stdcall';

function GetWindowThreadProcessId(hWnd: HWND; var lpdwProcessId: DWORD): DWORD;
  external 'GetWindowThreadProcessId@user32.dll stdcall';

function SendMessageTimeoutW(
  hWnd: HWND;
  Msg: UINT;
  wParam: Longint;
  lParam: Longint;
  fuFlags: UINT;
  uTimeout: UINT;
  var lpdwResult: DWORD): Longint;
  external 'SendMessageTimeoutW@user32.dll stdcall';

function GetTargetExePath(): string;
begin
  // Only processes whose full image path equals this exact target count as
  // "the installed app"; other MortalSC.exe copies in other directories are left alone.
  Result := AddBackslash(ExpandConstant('{app}')) + MORTALSC_EXE_NAME;
end;

function QueryProcessImagePath(ProcessId: DWORD): string;
var
  ProcessHandle: THandle;
  Buffer: String;
  Size: DWORD;
begin
  Result := '';
  ProcessHandle := OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, ProcessId);
  if ProcessHandle = 0 then
    Exit;
  try
    SetLength(Buffer, 1024);
    Size := Length(Buffer);
    if QueryFullProcessImageNameW(ProcessHandle, 0, Buffer, Size) then
    begin
      if Size > 0 then
      begin
        SetLength(Buffer, Size);
        Result := Buffer;
      end;
    end;
  finally
    CloseHandle(ProcessHandle);
  end;
end;

function CollectTargetProcesses(const TargetExePath: string; var PidList: TProcessIdList): Boolean;
var
  Snapshot: THandle;
  Entry: TProcessEntry32W;
  ProcessId: DWORD;
  ImagePath: string;
begin
  PidList.Count := 0;
  Result := False;
  Snapshot := CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if Snapshot = INVALID_HANDLE_VALUE then
    Exit;
  try
    Entry.dwSize := SizeOf(Entry);
    if Process32FirstW(Snapshot, Entry) then
    begin
      repeat
        ProcessId := Entry.th32ProcessID;
        if (ProcessId <> 0) and (PidList.Count < 256) then
        begin
          ImagePath := QueryProcessImagePath(ProcessId);
          if (ImagePath <> '') and (CompareText(ImagePath, TargetExePath) = 0) then
          begin
            PidList.Pids[PidList.Count] := ProcessId;
            PidList.Count := PidList.Count + 1;
            Result := True;
          end;
        end;
      until not Process32NextW(Snapshot, Entry);
    end;
  finally
    CloseHandle(Snapshot);
  end;
end;

function IsPidInList(const PidList: TProcessIdList; ProcessId: DWORD): Boolean;
var
  I: Integer;
begin
  Result := False;
  for I := 0 to PidList.Count - 1 do
  begin
    if PidList.Pids[I] = ProcessId then
    begin
      Result := True;
      Exit;
    end;
  end;
end;

function IsMortalSCRunning(): Boolean;
var
  PidList: TProcessIdList;
begin
  Result := CollectTargetProcesses(GetTargetExePath(), PidList);
end;

function WaitForMortalSCExit(TimeoutMs, StepMs: Integer): Boolean;
var
  Elapsed: Integer;
begin
  Elapsed := 0;
  while Elapsed < TimeoutMs do
  begin
    if not IsMortalSCRunning() then
    begin
      Result := True;
      Exit;
    end;
    Sleep(StepMs);
    Elapsed := Elapsed + StepMs;
  end;
  Result := not IsMortalSCRunning();
end;

function FindTargetTrayWindow(const PidList: TProcessIdList): HWND;
var
  TrayHwnd: HWND;
  TrayPid: DWORD;
begin
  Result := 0;
  TrayHwnd := FindWindowByClassName(MORTALSC_TRAY_CLASS);
  if TrayHwnd = 0 then
    Exit;
  TrayPid := 0;
  GetWindowThreadProcessId(TrayHwnd, TrayPid);
  // Only message the tray window when its owning process is the exact target exe.
  if IsPidInList(PidList, TrayPid) then
    Result := TrayHwnd;
end;

function TryGracefulCloseMortalSC(EndSessionTimeoutMs, WaitTimeoutMs: Integer): Boolean;
var
  PidList: TProcessIdList;
  TrayHwnd: HWND;
  MsgResult: DWORD;
begin
  CollectTargetProcesses(GetTargetExePath(), PidList);
  TrayHwnd := FindTargetTrayWindow(PidList);
  if TrayHwnd <> 0 then
  begin
    MsgResult := 0;
    if SendMessageTimeoutW(TrayHwnd, WM_QUERYENDSESSION, 0, 0, SMTO_ABORTIFHUNG, 1500, MsgResult) <> 0 then
    begin
      if MsgResult <> 0 then
      begin
        SendMessageTimeoutW(TrayHwnd, WM_ENDSESSION, 1, 0, SMTO_ABORTIFHUNG, EndSessionTimeoutMs, MsgResult);
      end;
    end;
  end;
  Result := WaitForMortalSCExit(WaitTimeoutMs, 150);
end;

function ForceTerminateMortalSC(WaitTimeoutMs: Integer): Boolean;
var
  PidList: TProcessIdList;
  I: Integer;
  ResultCode: Integer;
  TaskKillPath: string;
begin
  CollectTargetProcesses(GetTargetExePath(), PidList);
  if PidList.Count = 0 then
  begin
    Result := True;
    Exit;
  end;

  // Force only the PIDs that matched the target image path. Never use /IM,
  // which would terminate same-named processes from other install locations.
  TaskKillPath := ExpandConstant('{sys}\taskkill.exe');
  for I := 0 to PidList.Count - 1 do
  begin
    Exec(TaskKillPath, '/F /PID ' + IntToStr(PidList.Pids[I]), '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
  end;
  Result := WaitForMortalSCExit(WaitTimeoutMs, 200);
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  PromptText: string;
begin
  Result := '';
  if not IsMortalSCRunning() then
    Exit;

  // Silent installations only attempt graceful shutdown; never force-kill or
  // show dialogs in silent mode, because an active recording could lose data.
  if WizardSilent() then
  begin
    if TryGracefulCloseMortalSC(5000, 4000) then
      Exit;
    Result :=
      'MortalSC is currently running and could not be closed automatically in silent mode. ' +
      'Please exit MortalSC from the system tray and retry installation.';
    Exit;
  end;

  PromptText :=
    '检测到 MortalSC 正在运行（仅匹配当前安装目录下的 MortalSC.exe），需要先关闭程序才能继续安装。' + #13#10 + #13#10 +
    '如果当前正在录制，请先手动停止并保存视频。点击「是」将先请求 MortalSC 保存并正常退出并等待其完成；' +
    '若在等待时间内未能退出，安装程序将强制结束该进程，正在录制但尚未封口保存的内容可能丢失。' + #13#10 +
    '点击「否」取消安装。';

  if MsgBox(PromptText, mbConfirmation, MB_YESNO or MB_DEFBUTTON2) <> IDYES then
  begin
    Result := '安装已取消。请先保存录制内容并从系统托盘退出 MortalSC 后再重试安装。';
    Exit;
  end;

  if TryGracefulCloseMortalSC(8000, 5000) then
    Exit;

  if ForceTerminateMortalSC(5000) then
    Exit;

  Result :=
    '无法关闭正在运行的 MortalSC 进程（等待退出超时）。' +
    '请手动从系统托盘或任务管理器结束当前安装目录下的 MortalSC.exe 后重新运行安装程序。';
end;

const
  kRunSubKey = 'Software\Microsoft\Windows\CurrentVersion\Run';

// Deletes the MortalSC autostart value from one Run key (Inno Setup's script
// engine passes root keys as Integer: HKEY_CURRENT_USER / HKEY_USERS). Returns
// True when the value is gone afterwards (absent or deleted); a failed
// RegDeleteValue is logged instead of being ignored, so the uninstall log shows
// a leftover entry. Only a value named after this application that launches
// MortalSC.exe is touched.
function RemoveAutoStartValue(RootKey: Integer; const KeyPath: string): Boolean;
var
  Value: string;
begin
  Result := True;
  if not RegValueExists(RootKey, KeyPath, '{#MyAppName}') then
    Exit;
  if RegQueryStringValue(RootKey, KeyPath, '{#MyAppName}', Value) then
  begin
    if Pos('\mortalsc.exe', Lowercase(Value)) = 0 then
    begin
      // Keep '[' off the start of a line: Inno Setup parses such a line as a section tag.
      Log(Format('Uninstall: Run value "%s" in %s does not launch MortalSC ("%s"); left untouched.', [
        '{#MyAppName}', KeyPath, Value]));
      Exit;
    end;
  end;
  if RegDeleteValue(RootKey, KeyPath, '{#MyAppName}') then
    Log(Format('Uninstall: removed autostart value from %s', [KeyPath]))
  else
  begin
    Log(Format('Uninstall: RegDeleteValue failed for %s; the autostart entry is left behind. ' +
      'Remove it manually (Task Manager > Startup apps) if it is no longer wanted.', [KeyPath]));
    Result := False;
  end;
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  Sids: TArrayOfString;
  KeyPath: string;
  I: Integer;
  RemovedAll: Boolean;
begin
  // Remove the per-user HKCU Run autostart entry on uninstall; user configuration
  // under %USERPROFILE%\.mortalsc is intentionally preserved.
  if CurUninstallStep <> usUninstall then
    Exit;
  RemovedAll := RemoveAutoStartValue(HKEY_CURRENT_USER, kRunSubKey);
  // PrivilegesRequired=admin: HKEY_CURRENT_USER is the hive of the elevating
  // administrator, which is not necessarily the user who enabled autostart. Every
  // loaded user hive under HKEY_USERS is checked as well; only values named after
  // this application that launch MortalSC.exe are removed. Hives of users who are
  // not logged on are not loaded and cannot be cleaned here (documented limitation).
  if RegGetSubkeyNames(HKEY_USERS, '', Sids) then
  begin
    for I := 0 to GetArrayLength(Sids) - 1 do
    begin
      if (Sids[I] = '.DEFAULT') or (Pos('_Classes', Sids[I]) > 0) then
        Continue;
      KeyPath := Sids[I] + '\' + kRunSubKey;
      if not RegValueExists(HKEY_USERS, KeyPath, '{#MyAppName}') then
        Continue;
      if not RemoveAutoStartValue(HKEY_USERS, KeyPath) then
        RemovedAll := False;
    end;
  end;
  if not RemovedAll then
    Log('Uninstall: at least one autostart entry could not be removed; see the lines above.');
end;
