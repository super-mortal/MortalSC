; MortalSC Windows 11 Installer Script (Inno Setup 6)
; Self-contained unpackaged WinUI 3 + VC++ CRT deployment.
; Never modifies or deletes user configuration data in %USERPROFILE%\.mortalsc.

#define MyAppName "MortalSC"
#define MyAppVersion "0.3.0"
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
  WM_QUERYENDSESSION = $0011;
  WM_ENDSESSION = $0016;
  SMTO_ABORTIFHUNG = $0002;
  MORTALSC_TRAY_CLASS = 'MortalSC_TrayHost_Window_v1';
  MORTALSC_MUTEX_NAME = 'Local\MortalSC_SingleInstance_Mutex_v1';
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

function CreateToolhelp32Snapshot(dwFlags, th32ProcessID: DWORD): THandle;
  external 'CreateToolhelp32Snapshot@kernel32.dll stdcall';

function Process32FirstW(hSnapshot: THandle; var lppe: TProcessEntry32W): BOOL;
  external 'Process32FirstW@kernel32.dll stdcall';

function Process32NextW(hSnapshot: THandle; var lppe: TProcessEntry32W): BOOL;
  external 'Process32NextW@kernel32.dll stdcall';

function CloseHandle(hObject: THandle): BOOL;
  external 'CloseHandle@kernel32.dll stdcall';

function SendMessageTimeoutW(
  hWnd: HWND;
  Msg: UINT;
  wParam: Longint;
  lParam: Longint;
  fuFlags: UINT;
  uTimeout: UINT;
  var lpdwResult: DWORD): Longint;
  external 'SendMessageTimeoutW@user32.dll stdcall';

function ExtractWideCharArrayString(const Arr: array of WideChar): string;
var
  I: Integer;
begin
  Result := '';
  for I := 0 to GetArrayLength(Arr) - 1 do
  begin
    if Ord(Arr[I]) = 0 then
      Break;
    Result := Result + Arr[I];
  end;
end;

function IsProcessRunningByName(const TargetExeName: string): Boolean;
var
  Snapshot: THandle;
  Entry: TProcessEntry32W;
  ExeName: string;
begin
  Result := False;
  Snapshot := CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if Snapshot = INVALID_HANDLE_VALUE then
    Exit;
  try
    Entry.dwSize := SizeOf(Entry);
    if Process32FirstW(Snapshot, Entry) then
    begin
      repeat
        ExeName := ExtractWideCharArrayString(Entry.szExeFile);
        if CompareText(ExeName, TargetExeName) = 0 then
        begin
          Result := True;
          Break;
        end;
      until not Process32NextW(Snapshot, Entry);
    end;
  finally
    CloseHandle(Snapshot);
  end;
end;

function IsMortalSCRunning(): Boolean;
begin
  Result :=
    IsProcessRunningByName(MORTALSC_EXE_NAME) or
    (FindWindowByClassName(MORTALSC_TRAY_CLASS) <> 0) or
    CheckForMutexes(MORTALSC_MUTEX_NAME);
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

function TryGracefulCloseMortalSC(TimeoutMs: Integer): Boolean;
var
  TrayHwnd: HWND;
  MsgResult: DWORD;
begin
  TrayHwnd := FindWindowByClassName(MORTALSC_TRAY_CLASS);
  if TrayHwnd <> 0 then
  begin
    MsgResult := 0;
    if SendMessageTimeoutW(TrayHwnd, WM_QUERYENDSESSION, 0, 0, SMTO_ABORTIFHUNG, 1500, MsgResult) <> 0 then
    begin
      if MsgResult <> 0 then
      begin
        SendMessageTimeoutW(TrayHwnd, WM_ENDSESSION, 1, 0, SMTO_ABORTIFHUNG, 4000, MsgResult);
      end;
    end;
  end;
  Result := WaitForMortalSCExit(TimeoutMs, 150);
end;

function ForceTerminateMortalSC(TimeoutMs: Integer): Boolean;
var
  ResultCode: Integer;
begin
  // Only terminates processes matching exact image name MortalSC.exe.
  Exec(ExpandConstant('{sys}\taskkill.exe'), '/F /IM ' + MORTALSC_EXE_NAME, '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
  Result := WaitForMortalSCExit(TimeoutMs, 200);
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  PromptText: string;
begin
  Result := '';
  if not IsMortalSCRunning() then
    Exit;

  // In silent installations, attempt graceful shutdown only; never hang on dialogs
  // or forcefully discard unsaved recordings without user confirmation.
  if WizardSilent() then
  begin
    if TryGracefulCloseMortalSC(4000) then
      Exit;
    Result :=
      'MortalSC is currently running and could not be closed automatically in silent mode. ' +
      'Please exit MortalSC from the system tray and retry installation.';
    Exit;
  end;

  PromptText :=
    '检测到 MortalSC 正在运行，需要先关闭程序才能继续安装。' + #13#10 + #13#10 +
    '如果当前正在录制，请先手动停止并保存视频。点击「是」将立即关闭 MortalSC 并继续安装' +
    '（未保存的录制内容可能丢失）；点击「否」取消安装。';

  if MsgBox(PromptText, mbConfirmation, MB_YESNO or MB_DEFBUTTON2) <> IDYES then
  begin
    Result := '安装已取消。请先保存录制内容并从系统托盘退出 MortalSC 后再重试安装。';
    Exit;
  end;

  if TryGracefulCloseMortalSC(3500) then
    Exit;

  if ForceTerminateMortalSC(5000) then
    Exit;

  Result :=
    '无法关闭正在运行的 MortalSC 进程（等待退出超时）。' +
    '请手动从系统托盘或任务管理器结束 MortalSC.exe 后重新运行安装程序。';
end;
