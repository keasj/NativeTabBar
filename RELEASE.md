# Build and test NativeTabBar

Use Windows x64, Git, the Visual Studio C++ desktop workload and a Windows SDK.
Run these commands from the repository root in Developer PowerShell.
Visual Studio 2026 uses the .slnx solutions with v145. For Visual Studio 2022,
replace .slnx with .sln and v145 with v143.

~~~powershell
msbuild NativeTabBar.slnx /t:Build /p:Configuration=Release /p:Platform=x64
msbuild NativeTabBar.tests.slnx /t:Build /p:Configuration=Debug /p:Platform=x64
.\NativeTabBar.Tests\bin\v145\Debug\NativeTabBar.Tests.exe
powershell.exe -NoProfile -ExecutionPolicy Bypass -File tools/Check-LineEndings.ps1
~~~

The application is written to `NativeTabBar\Release\NativeTabBar.exe`.
Check each exit code before continuing.

## Local files

The tools create `.local-private/` for retained files and `artifacts/` for disposable work.
After all commands finish, you can delete the entire `artifacts/` directory.
Keep both directories out of Git. Store release notes and any manually prepared
GitHub assets under `.local-private/github/v<version>/`.

## Explorer integration

Run `./tools/Invoke-ShellRegression.ps1` on an unlocked, non-elevated desktop.
Close NativeTabBar first or use `-SuspendRunningApplication` to close and restart it.
Leave Explorer idle while the script opens and closes test windows.
Inspect the logs and `.local-private/shell-regression/<run>/result.json` for each
check's exit code, source fingerprint and executable SHA-256. Repeat after any
source or payload change. Test mouse gestures, mixed DPI, installation and upgrades separately.

## Build both installers

Install the Visual Studio Installer Projects extension. Update the version in
`NativeTabBar/NativeTabBar.rc` and both setup projects. Generate new ProductCode
and PackageCode GUIDs for each release and preserve the NativeTabBar UpgradeCode.
Close any running copy from the Release directory. Each setup project rebuilds
the Release application and runs the MSI patch as a post-build step.

~~~powershell
devenv.com NativeTabBar.setup.slnx /Rebuild "Release|x64" /Project NativeTabBar.Setup\NativeTabBar.vdproj /ProjectConfig Release
devenv.com NativeTabBar.setup_en.slnx /Rebuild "Release|x64" /Project NativeTabBar.Setup\NativeTabBar_en.vdproj /ProjectConfig Release
~~~

## Validate and package

Use separate directories under `.local-private/candidates/` for the two MSI payloads.
Each regression run also saves a copy of the tested executable next to its report.
`Start-Diagnostics.ps1` uses `.local-private/shell-regression/latest.json` by default
and writes sessions under `.local-private/diagnostics/`.

Extract the Japanese and English Setup.msi files from `NativeTabBar.Setup/Release`
and `NativeTabBar.Setup/Release_en` into separate directories. Use the extracted
executables for validation. Enter absolute paths without quotes. Stop on failure
and use the run-specific reports because each run replaces latest.json.

~~~powershell
$jaExe = Read-Host 'Japanese NativeTabBar.exe path'
$enExe = Read-Host 'English NativeTabBar.exe path'
$releaseVersion = (Get-Item -LiteralPath $enExe).VersionInfo.FileVersion
if ($releaseVersion -notmatch '^\d+\.\d+\.\d+\.\d+$') { throw 'Unexpected executable version format.' }

.\tools\Invoke-ShellRegression.ps1 -ApplicationExecutable $jaExe -SuspendRunningApplication
$jaEvidence = Read-Host 'Japanese run-specific result.json path'
.\tools\Invoke-ShellRegression.ps1 -ApplicationExecutable $enExe -SuspendRunningApplication
$enEvidence = Read-Host 'English run-specific result.json path'
.\tools\Prepare-Release.ps1 -Version $releaseVersion `
    -ExpectedJapaneseExecutable $jaExe -ExpectedExecutable $enExe `
    -JapaneseShellValidationReport $jaEvidence -ShellValidationReport $enEvidence
~~~

Check the packages and SHA256SUMS.txt under `.local-private/releases/v<version>/`.
Keep setup.exe and Setup.msi together in each language package.
