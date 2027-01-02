# Build both language variants from the same x86 application snapshot.
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if ($LASTEXITCODE -ne 0 -or !$vs) { throw 'Visual Studio with C++ build tools was not found.' }
$devenv = Join-Path $vs 'Common7\IDE\devenv.com'
$modern = (Get-Item -LiteralPath $devenv).VersionInfo.FileMajorPart -ge 18
$extension = if ($modern) { 'slnx' } else { 'sln' }
$configuration = if ($modern) { 'Release|x86' } else { 'Release|Any CPU' }

& (Join-Path $PSScriptRoot 'Build-SetupPayload.ps1') -Platform x86
if ($LASTEXITCODE -ne 0) { throw 'x86 payload build failed.' }

# TargetPlatform and SourcePath are project-wide in .vdproj. Stage copies so
# neither the x64 projects nor their existing release files are modified.
$work = Join-Path $root ('artifacts\setup-x86\' + [guid]::NewGuid().ToString('N'))
$setup = Join-Path $work 'NativeTabBar.Setup'
$payload = Join-Path $work 'NativeTabBar\Release'
[void][IO.Directory]::CreateDirectory($setup)
[void][IO.Directory]::CreateDirectory($payload)
Copy-Item -LiteralPath (Join-Path $root 'LICENSE') -Destination $work
Copy-Item -LiteralPath (Join-Path $root 'NativeTabBar\x86\Release\NativeTabBar.exe') -Destination $payload
$utf8 = [Text.UTF8Encoding]::new($false, $true)
$packages = foreach ($suffix in '', '_en') {
    $solution = "NativeTabBar.setup$suffix.$extension"
    $project = "NativeTabBar.Setup\NativeTabBar$suffix.vdproj"
    $sln = [IO.File]::ReadAllText((Join-Path $root $solution), $utf8)
    [IO.File]::WriteAllText((Join-Path $work $solution), $sln.Replace('Name="x64"', 'Name="x86"'), $utf8)
    $source = [IO.File]::ReadAllText((Join-Path $root $project), $utf8)
    if (!$source.Contains('"TargetPlatform" = "3:1"')) { throw "Unexpected platform in $project" }
    $source = $source.Replace('"TargetPlatform" = "3:1"', '"TargetPlatform" = "3:0"')
    # Run the pre/post steps here once per batch instead of inside each copy.
    $source = $source -replace '(?m)("(?:Pre|Post)BuildEvent" = "8:)[^\r\n]*', '$1"'
    foreach ($key in 'ProductCode', 'PackageCode') {
        $source = $source -replace ('("' + $key + '" = "8:)\{[^}]+\}'), ('$1' + [guid]::NewGuid().ToString('B').ToUpperInvariant())
    }
    [IO.File]::WriteAllText((Join-Path $work $project), $source, $utf8)
    $msi = Join-Path $setup "Release$suffix\Setup.msi"
    & $devenv (Join-Path $work $solution) /Rebuild $configuration /Project $project /ProjectConfig Release | Out-Host
    if ($LASTEXITCODE -ne 0 -or !(Test-Path -LiteralPath $msi)) { throw "Installer build failed: $project" }
    $msi
}
& (Join-Path $PSScriptRoot 'Patch-SetupMsiPreClose.ps1') -MsiPath $packages -RefreshProductCode
foreach ($msi in $packages) {
    $folder = Split-Path -Parent $msi
    $out = Join-Path $root ('NativeTabBar.Setup\x86\' + (Split-Path -Leaf $folder))
    [void][IO.Directory]::CreateDirectory($out)
    Copy-Item -LiteralPath $msi, (Join-Path $folder 'setup.exe') -Destination $out -Force
    Write-Output (Join-Path $out 'Setup.msi')
}
