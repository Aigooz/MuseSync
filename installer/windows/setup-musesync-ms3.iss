; MuseSync for MuseScore 3 — 安装器
;
; 与 setup-musetone.iss 分开是刻意的：MuseScore 3 版不是 VST3，安装目标、启用
; 方式和运行形态都不一样，混在一个安装器里会让人以为「装完就能在 MuseScore 里
; 看到 VST3」。
;
; 此安装器只放伴随 EXE 和 QML 桥接，不会覆盖、修改或注入官方的 MuseScore3.exe。
; 官方 3.6.2 使用 QML 元数据、UIA 播放位置和播放器自己的 WASAPI。
;
; 构建：
;   ISCC /DMyBuildDir=<build> /DMySourceDir=<repo> setup-musesync-ms3.iss
;
; 这个安装器做三件事：
;   1. 把播放器放到 {app}
;   2. 把桥接插件放进 MuseScore 3 的插件目录（默认「我的插件」，可改）
;   3. 提示用户去插件管理器里启用一次

#ifndef MyBuildDir
  #define MyBuildDir "..\..\build-ms3"
#endif
#ifndef MySourceDir
  #define MySourceDir "..\.."
#endif
#ifndef MyOutputDir
  #define MyOutputDir MyBuildDir + "\setup-out-ms3"
#endif
; The player EXE lives at the build root for Ninja builds and under the
; per-config directory (e.g. Release\) for Visual Studio builds. The packaging
; script passes the resolved path via /DMyPlayerPath; this default keeps the
; script usable on its own with a flat Ninja build directory.
#ifndef MyPlayerPath
  #define MyPlayerPath MyBuildDir + "\MuseSync-MuseScore3.exe"
#endif
#define MyAppVersion ReadIni(AddBackslash(SourcePath) + "release.ini", "Release", "Version", "")
#if MyAppVersion == ""
  #error Missing release.ini version
#endif

[Setup]
AppId={{B7E42A61-9C3F-4E28-8A5D-2F6C1E9A4471}
AppName=MuseSync for MuseScore 3
AppVersion={#MyAppVersion}
AppVerName=MuseSync for MuseScore 3 {#MyAppVersion}
AppPublisher=MuseSync contributors
AppPublisherURL=https://github.com/Aigooz/MuseSync
; Never let a wizard or unattended run derive `{app}` down to a bare drive/root.
; The previous silent deployment omitted /DIR and unwittingly wrote into C:\Program.
; An explicit /DIR remains supported, but the normal install needs no guessing.
DefaultDirName={autopf}\MuseSync
UsePreviousAppDir=no
UsePreviousSetupType=no
UsePreviousTasks=no
DisableProgramGroupPage=yes
OutputDir={#MyOutputDir}
OutputBaseFilename=MuseSync-MuseScore3-Setup-{#MyAppVersion}-Windows-x64
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
PrivilegesRequired=admin
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0
LicenseFile={#MySourceDir}\LICENSE
UninstallDisplayName=MuseSync for MuseScore 3 {#MyAppVersion}
CloseApplications=no
RestartApplications=no
SetupLogging=yes

[Languages]
Name: "zhcn"; MessagesFile: "compiler:Default.isl,ChineseSimplified.isl"

[Files]
; 播放器
Source: "{#MyPlayerPath}"; DestDir: "{app}"; Flags: ignoreversion
; 桥接插件 —— 安装到用户选的 MuseScore 3 插件目录
Source: "{#MySourceDir}\companion\MuseSyncMS3\MuseSyncMS3.qml"; DestDir: "{code:PluginDir}"; Flags: ignoreversion
Source: "{#MySourceDir}\companion\MuseSyncMS3\MS3Snapshot.js"; DestDir: "{code:PluginDir}"; Flags: ignoreversion
; 文档与许可
Source: "{#MySourceDir}\LICENSE"; DestDir: "{app}"
Source: "{#MySourceDir}\THIRD_PARTY_NOTICES.md"; DestDir: "{app}"
Source: "{#MySourceDir}\CHANGELOG.md"; DestDir: "{app}"
Source: "{#MySourceDir}\docs\MS3-ARCHITECTURE.md"; DestDir: "{app}"; DestName: "架构说明.md"

[Icons]
Name: "{autoprograms}\MuseSync 播放器（MuseScore 3）"; Filename: "{app}\MuseSync-MuseScore3.exe"
Name: "{autodesktop}\MuseSync 播放器（MuseScore 3）"; Filename: "{app}\MuseSync-MuseScore3.exe"; Tasks: desktopicon
Name: "{app}\使用说明"; Filename: "{app}\使用说明.txt"; IconFilename: "{sys}\shell32.dll"; IconIndex: 70

[Tasks]
Name: "desktopicon"; Description: "创建桌面快捷方式"; GroupDescription: "附加任务："

[Registry]
Root: HKLM; Subkey: "Software\Musesync-MuseScore3"; ValueType: string; ValueName: "PluginDir"; ValueData: "{code:PluginDir}"; Flags: uninsdeletevalue uninsdeletekeyifempty

[Run]
Filename: "{app}\使用说明.txt"; Description: "查看怎么在 MuseScore 3 里启用"; Flags: postinstall shellexec nowait skipifsilent unchecked

[UninstallDelete]
Type: files; Name: "{app}\使用说明.txt"
Type: files; Name: "{app}\使用说明.lnk"

[Code]
var
  PluginPage: TInputDirWizardPage;

function InitializeUninstall(): Boolean;
begin
  Result := True;
  // Remove only the MuseScore-3-specific destination recorded by this build.
  // The older `Software\MuseSync` key was a development-build namespace shared
  // with another component, so leave it untouched. User plugin files stay in
  // place as well: this uninstaller must never remove unrelated MuseScore items.
  RegDeleteValue(HKLM, 'Software\Musesync-MuseScore3', 'PluginDir');
  RegDeleteKeyIfEmpty(HKLM, 'Software\Musesync-MuseScore3');
end;

function PreviousPluginDir(): String;
begin
  Result := '';
  // A development build wrote its plugin destination under a broad key that
  // predates the final installer. Read it only as a migration fallback.
  if not RegQueryStringValue(HKLM, 'Software\Musesync-MuseScore3', 'PluginDir', Result) then
    RegQueryStringValue(HKLM, 'Software\MuseSync', 'MuseScore3PluginDir', Result);
end;

function MuseScore3Root(Param: String): String;
var
  Keys: TArrayOfString;
  I: Integer;
  Key, Path, Name: String;
begin
  Result := '';
  // 先在已安装程序里找 MuseScore 3
  if RegGetSubkeyNames(HKLM, 'SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall', Keys) then
    for I := 0 to GetArrayLength(Keys) - 1 do
    begin
      Key := 'SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\' + Keys[I];
      if RegQueryStringValue(HKLM, Key, 'DisplayName', Name) and (Pos('MuseScore 3', Name) > 0) then
        if RegQueryStringValue(HKLM, Key, 'InstallLocation', Path) and
           FileExists(AddBackslash(Path) + 'bin\MuseScore3.exe') then
        begin
          Result := Path;
          exit;
        end;
    end;
  // 再试常见位置
  Path := ExpandConstant('{autopf}\MuseScore 3');
  if FileExists(AddBackslash(Path) + 'bin\MuseScore3.exe') then begin Result := Path; exit; end;
  Path := 'D:\Musescore3';
  if FileExists(AddBackslash(Path) + 'bin\MuseScore3.exe') then Result := Path;
end;

function IsSafeAppDir(Path: String): Boolean;
var
  Root: String;
  Autopf: String;
  ProgramFiles: String;
begin
  Path := RemoveBackslash(Path);
  Root := RemoveBackslash(ExpandConstant('{sd}'));
  Autopf := RemoveBackslash(ExpandConstant('{autopf}'));
  ProgramFiles := RemoveBackslash(ExpandConstant('{commonpf}'));
  // Reject the literal locations this guard exists to protect.
  if CompareText(Path, Autopf) = 0 then
  begin
    Result := False;
    exit;
  end;
  if CompareText(Path, ProgramFiles) = 0 then
  begin
    Result := False;
    exit;
  end;
  if CompareText(Path, RemoveBackslash(ExpandConstant('{commonpf32}'))) = 0 then
  begin
    Result := False;
    exit;
  end;
  if CompareText(Path, RemoveBackslash(ExpandConstant('{commonpf64}'))) = 0 then
  begin
    Result := False;
    exit;
  end;
  // Require at least one directory below the Windows drive root. This is an
  // integer/string computation, not a boolean short-circuit chain.
  if Length(Path) <= Length(Root) + 1 then
  begin
    Result := False;
    exit;
  end;
  Result := CompareText(Copy(Path, 1, Length(Root) + 1), Root + '\') = 0;
end;

function DefaultPluginDir(): String;
var
  Root: String;
begin
  // MuseScore 3 的「我的插件」默认在「我的文档/MuseScore3/插件」。
  Result := PreviousPluginDir();
  if Result <> '' then exit;
  Result := ExpandConstant('{userdocs}\MuseScore3\插件');
end;

function PluginDir(Param: String): String;
begin
  // A command-line override lets a silent install (and its automated test) target
  // a throwaway folder instead of the user's real plugin directory.
  Result := ExpandConstant('{param:PLUGINDIR|}');
  if Result = '' then
  begin
    if (PluginPage <> nil) and (PluginPage.Values[0] <> '') then
      Result := RemoveBackslash(PluginPage.Values[0])
    else
      Result := DefaultPluginDir();
  end;
end;

procedure InitializeWizard();
begin
  PluginPage := CreateInputDirPage(wpSelectTasks,
    'MuseScore 3 插件目录',
    '桥接插件要装到哪里？',
    'MuseSync 的桥接插件需要放进 MuseScore 3 的「我的插件」文件夹。' + #13#10 +
    '默认位置是「文档\MuseScore3\插件」，一般不用改。' + #13#10 + #13#10 +
    '如果不确定，可以打开 MuseScore 3 →「编辑 > 首选项 > 常规」查看「我的插件」路径。' + #13#10 +
    '装好后需要在 MuseScore 3 的「插件管理器」里启用一次。',
    False, '');
  PluginPage.Add('插件目录：');
  // Resolve the saved destination once, before any install file is processed.
  // PluginDir() checks {param:PLUGINDIR} first, so silent installs still work.
  PluginPage.Values[0] := DefaultPluginDir();
end;

function NextButtonClick(CurPageID: Integer): Boolean;
begin
  Result := True;
  if CurPageID = wpSelectDir then
  begin
    if not IsSafeAppDir(WizardDirValue()) then
    begin
      MsgBox('播放器不能直接安装到磁盘根目录或 Program Files 根目录。' + #13#10 +
             '请选择一个专用文件夹，例如 C:\Program Files\MuseSync。', mbError, MB_OK);
      Result := False;
      exit;
    end;
  end;
  if CurPageID = PluginPage.ID then
  begin
    if PluginPage.Values[0] = '' then
    begin
      MsgBox('请选择 MuseScore 3 的插件目录。', mbError, MB_OK);
      Result := False;
      exit;
    end;
    // Never create arbitrary directories during the pre-install phase. The
    // directory page normally runs before `{app}` is created, and its filesystem
    // callbacks are not a reliable gate for validating /DIR. Let [Files] create
    // the selected destination at install time instead.
  end;
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  Root: String;
  Note: String;
begin
  if CurStep <> ssPostInstall then exit;

  // 顺手给出「在哪儿开插件管理器」的提示，避免用户装完找不到入口。
  Root := MuseScore3Root('');
  Note := 'MuseSync 桥接已安装到：' + #13#10 + PluginDir('') + #13#10 + #13#10 +
          '接下来：' + #13#10 +
          '1. 打开 MuseScore 3' + #13#10 +
          '2. 「编辑 > 插件管理器」，勾选 MuseSyncMS3，确定' + #13#10 +
          '3. 「插件 > MuseSyncMS3」运行一次' + #13#10 +
          '4. 打开 MuseSync 播放器，载入伴奏，勾选「跟随谱面」' + #13#10 + #13#10 +
          '注意：本安装包不会替换或修改 MuseScore3.exe。' + #13#10 +
          '播放器使用 QML 元数据、UIA 播放位置和独立 WASAPI。' + #13#10 + #13#10 +
          '播放器位置：' + ExpandConstant('{app}') + #13#10 +
          '详细说明见安装目录里的「使用说明.txt」和「架构说明.md」。';
  // {app} already exists at this point (the [Files] section created it).
  SaveStringToFile(ExpandConstant('{app}\使用说明.txt'), Note, False);
end;
