#Requires -Version 7.0
<#
打包 MuseScore 3 版（伴随播放器 + 桥接插件）。

与 packa‌ge-windows.ps1 分开是刻意的：MuseScore 3 版不是一个 VST3，安装目标、
运行方式都不同，混在同一个安装器里会让人以为「装完就能在 MuseScore 3 里看到
插件」，而实际需要同时运行播放器。

产物（都在 dist/releases/<version>/）：
  MuseSync-MuseScore3-Setup-<version>-Windows-x64.exe  一键安装包（推荐）
  MuseSync-MuseScore3-<version>-Windows-x64.zip        便携包（手动拷文件用）
  SHA256SUMS-ms3.txt

这两个产物只含伴随播放器和 QML 桥接，不包含或覆盖 MuseScore3.exe，也不运行
任何进程内音频/transport 路线。支持目标是未修改的官方 MuseScore 3.6.2。

安装包需要 Inno Setup 6；本机没有就只出便携包，不让整个打包失败。
#>
[CmdletBinding()]
param(
    [string] $BuildDirectory = 'build-ms3',
    [string] $OutputDirectory = '',
    [string] $IsccPath = '',
    [switch] $PortableOnly
)
$ErrorActionPreference = 'Stop'
$root = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))

function AbsolutePath([string] $Path) {
    if ([IO.Path]::IsPathRooted($Path)) { return [IO.Path]::GetFullPath($Path) }
    return [IO.Path]::GetFullPath((Join-Path $root $Path))
}

$build = AbsolutePath $BuildDirectory
$cmake = Get-Content -LiteralPath (Join-Path $root 'CMakeLists.txt') -Raw
$version = [regex]::Match($cmake, 'project\(MuseTone VERSION ([0-9]+\.[0-9]+\.[0-9]+)').Groups[1].Value
if (-not $version) { throw 'Cannot read project version' }
if (-not $OutputDirectory) { $OutputDirectory = "dist/releases/$version" }
$output = AbsolutePath $OutputDirectory

# The CI build uses the Visual Studio generator (per-config output), while local
# Ninja trees put the EXE at the build root. Resolve either layout.
$playerCandidates = @(
    (Join-Path $build 'MuseSync-MuseScore3.exe'),
    (Join-Path $build 'Release\MuseSync-MuseScore3.exe'),
    (Join-Path $build 'RelWithDebInfo\MuseSync-MuseScore3.exe'),
    (Join-Path $build 'Debug\MuseSync-MuseScore3.exe')
)
$player = $playerCandidates | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
if (-not $player) {
    $found = Get-ChildItem -LiteralPath $build -Recurse -File -Filter 'MuseSync-MuseScore3.exe' -ErrorAction SilentlyContinue |
        Where-Object { $_.FullName -notmatch '\\setup-out' } | Select-Object -First 1
    if ($found) { $player = $found.FullName }
}
if (-not $player) {
    throw "未找到播放器（已查找：$($playerCandidates -join '; ')，并在构建目录中递归搜索）。先执行：cmake --build <build> --config Release --target MuseSyncMs3Player"
}

$stageParent = (Resolve-Path -LiteralPath $build).ProviderPath
$staging = Join-Path $stageParent ('ms3-stage-' + [Guid]::NewGuid().ToString('N'))
$package = Join-Path $staging "MuseSync-MuseScore3-$version-Windows-x64"
$bridge = Join-Path $package 'MuseScore3-Bridge'
New-Item -ItemType Directory -Path $staging | Out-Null
New-Item -ItemType Directory -Path $package, $bridge | Out-Null

Copy-Item -LiteralPath $player -Destination $package -Force
foreach ($file in @('MuseSyncMS3.qml', 'MS3Snapshot.js')) {
    Copy-Item -LiteralPath (Join-Path $root "companion/MuseSyncMS3/$file") `
              -Destination (Join-Path $bridge $file) -Force
}
foreach ($file in @('LICENSE', 'THIRD_PARTY_NOTICES.md', 'CHANGELOG.md')) {
    Copy-Item -LiteralPath (Join-Path $root $file) -Destination $package -Force
}
# Ship the MuseScore 3 release notes and architecture note with the portable zip.
foreach ($doc in @("docs/RELEASE-$version-ms3.md", 'docs/MS3-ARCHITECTURE.md')) {
    $from = Join-Path $root $doc
    if (Test-Path -LiteralPath $from) {
        Copy-Item -LiteralPath $from -Destination (Join-Path $package (Split-Path -Leaf $doc)) -Force
    }
}

# A short, MS3-specific getting-started note lives beside the package.
$readme = Join-Path $package '安装说明.txt'
@"
MuseSync for MuseScore 3 $version

这一版不是 VST3 插件。MuseScore 3 不支持 VST 插件，插件接口也不提供音频播放
和播放位置，所以由两个部分配合：

  1. MuseSync-MuseScore3.exe   伴奏播放器（复用 MuseScore 4 版界面）
  2. MuseScore3-Bridge\        桥接插件

这个安装包不修改、不替换、不注入官方的 MuseScore3.exe。播放器使用后台桥接
读取谱面元数据，使用 UI Automation 读取播放位置，并通过独立 WASAPI 输出伴奏。
它不会启动任何进程内音频或 transport 路线。

安装步骤
--------
1. 关闭 MuseScore 3。把 MuseScore3-Bridge 文件夹里的两个文件
   （MuseSyncMS3.qml、MS3Snapshot.js）一起复制到 MuseScore 3 的插件目录，
   替换该插件的旧文件。新播放器需要配合这两个新版桥接文件。
   默认位置一般是：
       C:\Users\<你的用户名>\Documents\MuseScore3\插件
   也可以在 MuseScore 3 里用「编辑 > 首选项 > 常规」查看「我的插件」路径。

2. 重新打开 MuseScore 3，进入「编辑 > 插件管理器」，勾选 MuseSyncMS3，确定。

3. 从「插件」菜单运行一次「MuseSyncMS3」。停靠在右侧的面板显示「已连接乐谱」
   就说明桥接在工作。之后它会留在后台跟随当前谱面。

4. 双击本包内的 MuseSync-MuseScore3.exe，点「打开音频」载入伴奏，
   在「同步对齐」里设好起始偏移，开启「跟随谱面」。在 MuseScore 中播放和暂停。
   如果使用一键安装包，现有快捷方式会自动指向新版播放器；便携包则从这个
   解压目录运行，或手动把快捷方式指向这里的 exe。

使用要点
--------
• 播放器读取状态栏上的小节/拍读数，并由后台 worker 跟随谱面元数据。
• 在波形上点一下可以请 MuseScore 跳到对应位置（需要桥接正在运行）。
• 换谱面不用重新配置：桥接会把新的速度与拍号自动发过来。
• 伴奏按 1.0 倍原速播放；设备采样率不同只做保音高重采样，不会为追随读数变速。
• 连续播放由音频设备推进；状态栏重复读数不会反复定位。暂停会停流并清空旧队列。
• 窗口位置、上次音频和同步参数会自动保存，下次启动恢复。

已知限制
--------
• 官方 3.6.2 的播放位置来自状态栏，是「小节/拍/刻度」级别，不是采样级。
• 官方 3.6.2 的播放状态优先读取播放按钮的 Toggle/checked；若不可用则根据位置
  变化推断，冻结 700 ms 后停止。长音、慢速乐谱可能暂停。实际效果需在目标
  宿主和音频设备上检查。
• 同一用户同时运行多个 MuseScore 3 时，兼容模式的桥接文件可能互相覆盖。
• MuseScore 3 没有 VST3 或宿主音频回调，因此不能提供 MuseScore 4 VST3
  完全相同的采样级 transport。

详细说明见本包中的 MS3-ARCHITECTURE.md。
"@ | Set-Content -LiteralPath $readme -Encoding UTF8

New-Item -ItemType Directory -Path $output -Force | Out-Null
$zip = Join-Path $output "MuseSync-MuseScore3-$version-Windows-x64.zip"
if (Test-Path -LiteralPath $zip) { Remove-Item -LiteralPath $zip -Force }
Compress-Archive -Path (Join-Path $package '*') -DestinationPath $zip -CompressionLevel Optimal

$hash = (Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash
$sums = Join-Path $output 'SHA256SUMS-ms3.txt'
"$hash  $(Split-Path -Leaf $zip)" | Set-Content -LiteralPath $sums -Encoding ASCII

$resolvedStage = (Resolve-Path -LiteralPath $staging).ProviderPath
if ($resolvedStage -ne [IO.Path]::GetFullPath($staging) -or
    [IO.Path]::GetDirectoryName($resolvedStage) -ne $stageParent -or
    -not [IO.Path]::GetFileName($resolvedStage).StartsWith('ms3-stage-')) {
    throw "临时目录路径未通过检查，保留供检查：$resolvedStage"
}
Remove-Item -LiteralPath $resolvedStage -Recurse -Force

Write-Output "package: $zip"
Write-Output "sha256 : $hash"
Write-Output "sums   : $sums"

#-------------------------------------------------------------------------------
# 一键安装包（可选）
#
# 便携包要求用户自己找插件目录、自己拷两个文件；安装包把这一步省掉。Inno Setup
# 不在的机器上只跳过它，不影响便携包产物。
#-------------------------------------------------------------------------------
if ($PortableOnly) {
    Write-Output 'installer: skipped (portable-only build)'
    exit 0
}

if (-not $IsccPath) {
    $candidates = @(
        "${env:ProgramFiles(x86)}/Inno Setup 6/ISCC.exe",
        "$env:LOCALAPPDATA/Programs/Inno Setup 6/ISCC.exe",
        "${env:ProgramFiles}/Inno Setup 6/ISCC.exe"
    )
    $IsccPath = $candidates | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
}

if (-not $IsccPath) {
    Write-Output 'installer: skipped (Inno Setup 6 not found; portable zip is complete)'
    exit 0
}

$iss = Join-Path $root 'installer/windows/setup-musesync-ms3.iss'
$setupOut = Join-Path $build 'setup-out-ms3'
New-Item -ItemType Directory -Path $setupOut -Force | Out-Null

& $IsccPath "/DMyBuildDir=$build" "/DMyOutputDir=$setupOut" "/DMySourceDir=$root" "/DMyPlayerPath=$player" $iss
if ($LASTEXITCODE -ne 0) { throw "Installer compiler failed: $LASTEXITCODE" }

$installer = Get-ChildItem -LiteralPath $setupOut -Filter '*.exe' |
    Sort-Object LastWriteTime -Descending | Select-Object -First 1
if (-not $installer) { throw 'Installer was not produced' }

$installerTarget = Join-Path $output $installer.Name
Copy-Item -LiteralPath $installer.FullName -Destination $installerTarget -Force

$installerHash = (Get-FileHash -LiteralPath $installerTarget -Algorithm SHA256).Hash
"$installerHash  $($installer.Name)" | Add-Content -LiteralPath $sums -Encoding ASCII

Write-Output "installer: $installerTarget"
Write-Output "sha256   : $installerHash"
