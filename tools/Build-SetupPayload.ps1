param([ValidateSet('x64', 'x86')][string]$Platform = 'x64')
$ErrorActionPreference = 'Stop'

$output = if ($Platform -eq 'x86') { 'NativeTabBar\x86\Release' } else { 'NativeTabBar\Release' }
$root = Split-Path -Parent $PSScriptRoot
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (-not (Test-Path -LiteralPath $vswhere)) { throw 'Visual Studio Installer (vswhere.exe) was not found.' }
$installation = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if ($LASTEXITCODE -ne 0 -or [string]::IsNullOrWhiteSpace($installation)) {
    throw 'Visual Studio with C++ build tools was not found.'
}
$msbuild = Join-Path $installation 'MSBuild\Current\Bin\MSBuild.exe'
if (-not (Test-Path -LiteralPath $msbuild)) { throw "MSBuild was not found: $msbuild" }
$solution = if ((Get-Item -LiteralPath $msbuild).VersionInfo.FileMajorPart -ge 18) {
    'NativeTabBar.slnx'
} else {
    'NativeTabBar.sln'
}
Write-Output "Rebuilding NativeTabBar Release|$Platform before packaging ($solution)."
& $msbuild (Join-Path $root $solution) /t:Rebuild /p:Configuration=Release /p:Platform=$Platform /v:minimal /nologo
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
if (-not (Test-Path -LiteralPath (Join-Path $root "$output\NativeTabBar.exe"))) {
    throw 'The rebuilt NativeTabBar executable was not found.'
}
