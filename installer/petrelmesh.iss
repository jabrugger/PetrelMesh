; PetrelMesh Windows Installer / Upgrader (Inno Setup 6.3+ / 7.x)

#ifndef AppVersion
  #define AppVersion "0.9.0-beta"
#endif
#ifndef BuildDir
  #define BuildDir "..\build"
#endif
#ifndef OutputDir
  #define OutputDir "..\dist"
#endif
#ifndef OutputBase
  #define OutputBase "PetrelMesh-Setup-x64"
#endif

[Setup]
AppId={{8F3E6D2B-4C7A-4F9E-9A1D-5E2B7C8A4D10}
AppName=PetrelMesh
AppVersion={#AppVersion}
AppVerName=PetrelMesh {#AppVersion}
AppPublisher=PetrelMesh
AppPublisherURL=https://github.com/jabrugger/PetrelMesh
AppSupportURL=https://github.com/jabrugger/PetrelMesh
DefaultDirName={autopf}\PetrelMesh
DefaultGroupName=PetrelMesh
UsePreviousAppDir=yes
UsePreviousGroup=yes
UsePreviousTasks=yes
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
PrivilegesRequired=admin
ChangesEnvironment=yes
WizardStyle=modern
SetupIconFile=..\docs\assets\petrelmesh.ico
UninstallDisplayIcon={app}\petrelmesh-tray.exe
UninstallDisplayName=PetrelMesh {#AppVersion}
Compression=lzma2/ultra64
SolidCompression=yes
OutputDir={#OutputDir}
OutputBaseFilename={#OutputBase}
CloseApplications=yes
RestartApplications=no
ShowLanguageDialog=no
LanguageDetectionMethod=uilanguage

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"
Name: "spanish"; MessagesFile: "compiler:Languages\Spanish.isl"

[CustomMessages]
english.TaskGroupSystem=Service, tray and environment:
english.TaskInstallService=Register or upgrade the Windows Service (automatic startup)
english.TaskTrayAutostart=Launch System Tray companion automatically on sign-in
english.TaskAddPath=Add PetrelMesh folder to system PATH
english.ServicePageTitle=Windows Service
english.ServicePageSubtitle=Specify the Windows Service name for PetrelMesh.
english.ServicePageDesc=Upgrades preserve existing petrelmesh.toml and logs\. If the service was running prior to the upgrade, it will restart automatically when setup finishes.
english.ServiceNameLabel=Windows Service name:
english.LaunchTray=Launch PetrelMesh System Tray now
english.ConfirmDeleteData=Do you also want to delete your configuration file (petrelmesh.toml) and logs directory?%n%nChoose "No" to keep them for future installations.
english.IconTray=PetrelMesh System Tray
english.IconWebConfig=PetrelMesh Web Configurator
english.IconConfigFile=Configuration (petrelmesh.toml)
english.IconLogsDir=Logs Folder
english.IconGuide=Installation & Operations Guide
english.IconUninstall=Uninstall PetrelMesh

spanish.TaskGroupSystem=Servicio, bandeja y entorno:
spanish.TaskInstallService=Registrar o actualizar el Servicio de Windows (arranque automático)
spanish.TaskTrayAutostart=Iniciar el monitor de bandeja automáticamente al iniciar sesión
spanish.TaskAddPath=Agregar la carpeta de PetrelMesh al PATH del sistema
spanish.ServicePageTitle=Servicio de Windows
spanish.ServicePageSubtitle=Indicá el nombre del servicio de Windows para PetrelMesh.
spanish.ServicePageDesc=En actualizaciones se conserva el servicio existente, tu petrelmesh.toml y la carpeta logs\. Si el servicio estaba ejecutándose, se reiniciará automáticamente al finalizar.
spanish.ServiceNameLabel=Nombre del servicio de Windows:
spanish.LaunchTray=Iniciar PetrelMesh System Tray ahora
spanish.ConfirmDeleteData=¿Deseás eliminar también tu archivo de configuración (petrelmesh.toml) y la carpeta de logs?%n%nElegí "No" para conservarlos para una futura reinstalación.
spanish.IconTray=PetrelMesh Bandeja del Sistema
spanish.IconWebConfig=PetrelMesh Configurador Web
spanish.IconConfigFile=Configuración (petrelmesh.toml)
spanish.IconLogsDir=Carpeta de Logs
spanish.IconGuide=Guía de Instalación y Operación
spanish.IconUninstall=Desinstalar PetrelMesh

[Tasks]
Name: "installservice"; Description: "{cm:TaskInstallService}"; GroupDescription: "{cm:TaskGroupSystem}"
Name: "trayautostart"; Description: "{cm:TaskTrayAutostart}"; GroupDescription: "{cm:TaskGroupSystem}"
Name: "addpath"; Description: "{cm:TaskAddPath}"; GroupDescription: "{cm:TaskGroupSystem}"; Flags: unchecked

[Dirs]
Name: "{app}\logs"; Flags: uninsneveruninstall

[Files]
Source: "{#BuildDir}\petrelmesh.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildDir}\petrelmesh-tray.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\config\petrelmesh.example.toml"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\config\petrelmesh.default.toml"; DestDir: "{app}"; DestName: "petrelmesh.toml"; Flags: onlyifdoesntexist uninsneveruninstall
Source: "..\README.md"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\LICENSE"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\docs\*"; DestDir: "{app}\docs"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{group}\{cm:IconTray}"; Filename: "{app}\petrelmesh-tray.exe"; Parameters: "--config ""{app}\petrelmesh.toml"" --name ""{code:GetServiceName}"""; WorkingDir: "{app}"; IconFilename: "{app}\petrelmesh-tray.exe"
Name: "{group}\{cm:IconWebConfig}"; Filename: "{app}\petrelmesh.exe"; Parameters: "ui --config ""{app}\petrelmesh.toml"""; WorkingDir: "{app}"; IconFilename: "{app}\petrelmesh.exe"
Name: "{group}\{cm:IconConfigFile}"; Filename: "{app}\petrelmesh.toml"; WorkingDir: "{app}"
Name: "{group}\{cm:IconLogsDir}"; Filename: "{app}\logs"
Name: "{group}\{cm:IconGuide}"; Filename: "{app}\docs\installation-and-operations.md"
Name: "{group}\{cm:IconUninstall}"; Filename: "{uninstallexe}"

[Registry]
Root: HKLM; Subkey: "Software\PetrelMesh"; ValueType: string; ValueName: "InstallDir"; ValueData: "{app}"; Flags: uninsdeletekey
Root: HKLM; Subkey: "Software\PetrelMesh"; ValueType: string; ValueName: "ServiceName"; ValueData: "{code:GetServiceName}"
Root: HKLM; Subkey: "Software\PetrelMesh"; ValueType: string; ValueName: "Version"; ValueData: "{#AppVersion}"
Root: HKLM; Subkey: "Software\PetrelMesh"; ValueType: string; ValueName: "Language"; ValueData: "{code:GetInitialLanguage}"
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: string; ValueName: "PetrelMeshTray"; ValueData: """{app}\petrelmesh-tray.exe"" --config ""{app}\petrelmesh.toml"" --name ""{code:GetServiceName}"""; Tasks: trayautostart; Flags: uninsdeletevalue

[Run]
Filename: "{app}\petrelmesh-tray.exe"; Parameters: "--config ""{app}\petrelmesh.toml"" --name ""{code:GetServiceName}"""; WorkingDir: "{app}"; Description: "{cm:LaunchTray}"; Flags: nowait postinstall skipifsilent

[Code]
const
  SC_MANAGER_CONNECT = $0001;
  SERVICE_QUERY_STATUS = $0004;
  SERVICE_STOPPED = 1;
  SERVICE_START_PENDING = 2;
  SERVICE_RUNNING = 4;
  WM_CLOSE_MSG = $0010;
  ENV_REG_KEY = 'SYSTEM\CurrentControlSet\Control\Session Manager\Environment';

type
  TServiceStatus = record
    dwServiceType: DWORD;
    dwCurrentState: DWORD;
    dwControlsAccepted: DWORD;
    dwWin32ExitCode: DWORD;
    dwServiceSpecificExitCode: DWORD;
    dwCheckPoint: DWORD;
    dwWaitHint: DWORD;
  end;

function OpenSCManagerW(lpMachineName, lpDatabaseName: string; dwDesiredAccess: DWORD): THandle;
  external 'OpenSCManagerW@advapi32.dll stdcall';
function OpenServiceW(hSCManager: THandle; lpServiceName: string; dwDesiredAccess: DWORD): THandle;
  external 'OpenServiceW@advapi32.dll stdcall';
function QueryServiceStatus(hService: THandle; var lpServiceStatus: TServiceStatus): BOOL;
  external 'QueryServiceStatus@advapi32.dll stdcall';
function CloseServiceHandle(hSCObject: THandle): BOOL;
  external 'CloseServiceHandle@advapi32.dll stdcall';
function PostMessageW(hWnd: HWND; Msg: UINT; wParam: LongInt; lParam: LongInt): BOOL;
  external 'PostMessageW@user32.dll stdcall';

var
  ServicePage: TInputQueryWizardPage;
  ServiceWasRunning: Boolean;
  ConfigExistedBeforeInstall: Boolean;
  CachedPrevServiceName: string;

function GetInitialLanguage(Param: string): string;
begin
  if ActiveLanguage = 'spanish' then
    Result := 'es'
  else
    Result := 'en';
end;

function SanitizeServiceName(const S: string): string;
var
  I: Integer;
  C: Char;
  R: string;
begin
  R := '';
  for I := 1 to Length(S) do
  begin
    C := S[I];
    if ((C >= 'A') and (C <= 'Z')) or
       ((C >= 'a') and (C <= 'z')) or
       ((C >= '0') and (C <= '9')) or
       (C = '_') or (C = '-') or (C = '.') then
      R := R + C;
  end;
  if R = '' then
    R := 'petrelmesh';
  Result := R;
end;

function GetServiceName(Param: string): string;
begin
  if Assigned(ServicePage) then
    Result := SanitizeServiceName(ServicePage.Values[0])
  else if CachedPrevServiceName <> '' then
    Result := SanitizeServiceName(CachedPrevServiceName)
  else
    Result := 'petrelmesh';
end;

function QueryServiceState(const SvcName: string): DWORD;
var
  Scm, Svc: THandle;
  St: TServiceStatus;
begin
  Result := 0;
  Scm := OpenSCManagerW('', '', SC_MANAGER_CONNECT);
  if Scm = 0 then
    Exit;
  try
    Svc := OpenServiceW(Scm, SvcName, SERVICE_QUERY_STATUS);
    if Svc <> 0 then
    begin
      try
        if QueryServiceStatus(Svc, St) then
          Result := St.dwCurrentState;
      finally
        CloseServiceHandle(Svc);
      end;
    end;
  finally
    CloseServiceHandle(Scm);
  end;
end;

procedure StopTrayApp();
var
  TrayHwnd: HWND;
  RC: Integer;
begin
  TrayHwnd := FindWindowByClassName('PetrelMeshTrayWindow');
  if TrayHwnd <> 0 then
  begin
    PostMessageW(TrayHwnd, WM_CLOSE_MSG, 0, 0);
    Sleep(600);
  end;
  Exec(ExpandConstant('{sys}\taskkill.exe'), '/F /IM petrelmesh-tray.exe', '', SW_HIDE, ewWaitUntilTerminated, RC);
end;

function StopServiceAndWait(const SvcName: string): Boolean;
var
  RC, I: Integer;
  State: DWORD;
begin
  State := QueryServiceState(SvcName);
  if (State = 0) or (State = SERVICE_STOPPED) then
  begin
    Result := True;
    Exit;
  end;
  Exec(ExpandConstant('{sys}\sc.exe'), 'stop "' + SvcName + '"', '', SW_HIDE, ewWaitUntilTerminated, RC);
  for I := 1 to 40 do
  begin
    State := QueryServiceState(SvcName);
    if (State = 0) or (State = SERVICE_STOPPED) then
    begin
      Result := True;
      Exit;
    end;
    Sleep(500);
  end;
  Result := False;
end;

function NormalizePathEntry(const P: string): string;
begin
  Result := Lowercase(Trim(P));
  while (Length(Result) > 1) and (Result[Length(Result)] = '\') do
    Delete(Result, Length(Result), 1);
end;

procedure AddDirToSystemPath(const Dir: string);
var
  CurPath, NormDir, Seg, Updated: string;
  P: Integer;
  Found: Boolean;
begin
  if not RegQueryStringValue(HKLM, ENV_REG_KEY, 'Path', CurPath) then
    CurPath := '';
  NormDir := NormalizePathEntry(Dir);
  Found := False;
  Updated := CurPath;

  while CurPath <> '' do
  begin
    P := Pos(';', CurPath);
    if P > 0 then
    begin
      Seg := Copy(CurPath, 1, P - 1);
      Delete(CurPath, 1, P);
    end
    else
    begin
      Seg := CurPath;
      CurPath := '';
    end;
    if NormalizePathEntry(Seg) = NormDir then
    begin
      Found := True;
      Break;
    end;
  end;

  if not Found then
  begin
    if (Updated <> '') and (Updated[Length(Updated)] <> ';') then
      Updated := Updated + ';';
    Updated := Updated + Dir;
    RegWriteExpandStringValue(HKLM, ENV_REG_KEY, 'Path', Updated);
  end;
end;

procedure RemoveDirFromSystemPath(const Dir: string);
var
  CurPath, NormDir, Seg, NewPath: string;
  P: Integer;
begin
  if not RegQueryStringValue(HKLM, ENV_REG_KEY, 'Path', CurPath) then
    Exit;
  NormDir := NormalizePathEntry(Dir);
  NewPath := '';

  while CurPath <> '' do
  begin
    P := Pos(';', CurPath);
    if P > 0 then
    begin
      Seg := Copy(CurPath, 1, P - 1);
      Delete(CurPath, 1, P);
    end
    else
    begin
      Seg := CurPath;
      CurPath := '';
    end;
    if (Trim(Seg) <> '') and (NormalizePathEntry(Seg) <> NormDir) then
    begin
      if NewPath <> '' then
        NewPath := NewPath + ';';
      NewPath := NewPath + Seg;
    end;
  end;

  RegWriteExpandStringValue(HKLM, ENV_REG_KEY, 'Path', NewPath);
end;

procedure InitializeWizard();
begin
  CachedPrevServiceName := 'petrelmesh';
  if RegQueryStringValue(HKLM, 'Software\PetrelMesh', 'ServiceName', CachedPrevServiceName) then
    CachedPrevServiceName := SanitizeServiceName(CachedPrevServiceName)
  else
    CachedPrevServiceName := 'petrelmesh';

  ServicePage := CreateInputQueryPage(
    wpSelectDir,
    ExpandConstant('{cm:ServicePageTitle}'),
    ExpandConstant('{cm:ServicePageSubtitle}'),
    ExpandConstant('{cm:ServicePageDesc}'));
  ServicePage.Add(ExpandConstant('{cm:ServiceNameLabel}'), False);
  ServicePage.Values[0] := CachedPrevServiceName;
end;

function PrepareToInstall(var NeedsRestart: Boolean): string;
var
  SvcName: string;
  SvcState: DWORD;
begin
  Result := '';
  NeedsRestart := False;
  ConfigExistedBeforeInstall := FileExists(ExpandConstant('{app}\petrelmesh.toml'));
  StopTrayApp();

  SvcName := GetServiceName('');
  SvcState := QueryServiceState(SvcName);
  ServiceWasRunning := (SvcState = SERVICE_RUNNING) or (SvcState = SERVICE_START_PENDING);
  if (SvcState <> 0) and (SvcState <> SERVICE_STOPPED) then
    StopServiceAndWait(SvcName);
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  SvcName, ExePath, CfgPath, BinCmd: string;
  TomlContent: AnsiString;
  TomlStr: string;
  RC: Integer;
begin
  if CurStep <> ssPostInstall then
    Exit;

  CfgPath := ExpandConstant('{app}\petrelmesh.toml');
  if (not ConfigExistedBeforeInstall) and FileExists(CfgPath) then
  begin
    if LoadStringFromFile(CfgPath, TomlContent) then
    begin
      TomlStr := String(TomlContent);
      StringChangeEx(TomlStr, 'language = "auto"', 'language = "' + GetInitialLanguage('') + '"', True);
      SaveStringToFile(CfgPath, AnsiString(TomlStr), False);
    end;
  end;

  if WizardIsTaskSelected('addpath') then
    AddDirToSystemPath(ExpandConstant('{app}'));

  if WizardIsTaskSelected('installservice') then
  begin
    SvcName := GetServiceName('');
    ExePath := ExpandConstant('{app}\petrelmesh.exe');

    if QueryServiceState(SvcName) = 0 then
    begin
      Exec(ExePath, 'service install --config "' + CfgPath + '" --name "' + SvcName + '"',
        ExpandConstant('{app}'), SW_HIDE, ewWaitUntilTerminated, RC);
    end
    else
    begin
      BinCmd := '\"' + ExePath + '\" service run --name \"' + SvcName + '\" --config \"' + CfgPath + '\"';
      Exec(ExpandConstant('{sys}\sc.exe'), 'config "' + SvcName + '" binPath= "' + BinCmd + '"',
        '', SW_HIDE, ewWaitUntilTerminated, RC);
    end;

    if ServiceWasRunning then
      Exec(ExpandConstant('{sys}\sc.exe'), 'start "' + SvcName + '"', '', SW_HIDE, ewWaitUntilTerminated, RC);
  end;
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  SvcName, ExePath, CfgPath, LogsDir: string;
  RC: Integer;
begin
  if CurUninstallStep = usUninstall then
  begin
    if not RegQueryStringValue(HKLM, 'Software\PetrelMesh', 'ServiceName', SvcName) then
      SvcName := 'petrelmesh';
    SvcName := SanitizeServiceName(SvcName);

    StopTrayApp();
    StopServiceAndWait(SvcName);

    ExePath := ExpandConstant('{app}\petrelmesh.exe');
    if FileExists(ExePath) then
      Exec(ExePath, 'service uninstall --name "' + SvcName + '"', ExpandConstant('{app}'), SW_HIDE, ewWaitUntilTerminated, RC);
    if QueryServiceState(SvcName) <> 0 then
      Exec(ExpandConstant('{sys}\sc.exe'), 'delete "' + SvcName + '"', '', SW_HIDE, ewWaitUntilTerminated, RC);

    RemoveDirFromSystemPath(ExpandConstant('{app}'));
  end
  else if CurUninstallStep = usPostUninstall then
  begin
    CfgPath := ExpandConstant('{app}\petrelmesh.toml');
    LogsDir := ExpandConstant('{app}\logs');
    if (not UninstallSilent) and (FileExists(CfgPath) or DirExists(LogsDir)) then
    begin
      if MsgBox(ExpandConstant('{cm:ConfirmDeleteData}'), mbConfirmation, MB_YESNO or MB_DEFBUTTON2) = IDYES then
      begin
        if FileExists(CfgPath) then
          DeleteFile(CfgPath);
        if DirExists(LogsDir) then
          DelTree(LogsDir, True, True, True);
        RemoveDir(ExpandConstant('{app}'));
      end;
    end;
  end;
end;
