param([ValidateSet('x64', 'x86')][string]$Platform = 'x64')
$ErrorActionPreference = 'Stop'
$projectPlatform = if ($Platform -eq 'x86') { 'Win32' } else { 'x64' }

$root = Split-Path -Parent $PSScriptRoot
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if ($LASTEXITCODE -ne 0 -or !$vs) { throw 'Visual Studio with C++ build tools was not found.' }
$msbuild = Join-Path $vs 'MSBuild\Current\Bin\MSBuild.exe'
$toolset = if ((Get-Item -LiteralPath $msbuild).VersionInfo.FileMajorPart -ge 18) { 'v145' } else { 'v143' }
$project = Join-Path $root 'NativeTabBar.Setup\InstallerClose.vcxproj'
$output = Join-Path $root ('artifacts\installer-close-builds\' + [guid]::NewGuid().ToString('N'))
& $msbuild $project /nologo /v:minimal /p:Configuration=Release /p:Platform=$projectPlatform /p:PlatformToolset=$toolset "/p:OutDir=$output/" "/p:IntDir=$output/obj/" | Out-Host
$exe = Join-Path $output 'InstallerClose.exe'
if ($LASTEXITCODE -ne 0 -or !(Test-Path -LiteralPath $exe -PathType Leaf)) { throw 'Installer close helper build failed.' }
$exe
