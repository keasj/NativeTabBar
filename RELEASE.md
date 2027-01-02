# Build and test NativeTabBar

Use Windows x64, Git, the Visual Studio C++ desktop workload and a Windows SDK.
Run these commands from the repository root in Developer PowerShell.
Visual Studio 2026 uses the .slnx solutions with v145. For Visual Studio 2022,
replace .slnx with .sln and v145 with v143.

~~~powershell
msbuild NativeTabBar.slnx /t:Build /p:Configuration=Release /p:Platform=x64
msbuild NativeTabBar.slnx /t:Build /p:Configuration=Release /p:Platform=x86
msbuild NativeTabBar.tests.slnx /t:Build /p:Configuration=Debug /p:Platform=x64
.\NativeTabBar.Tests\bin\v145\Debug\NativeTabBar.Tests.exe
powershell.exe -NoProfile -ExecutionPolicy Bypass -File tools/Check-LineEndings.ps1
~~~

The x64 output is `NativeTabBar\Release\NativeTabBar.exe` and the x86 output is
`NativeTabBar\x86\Release\NativeTabBar.exe`. For Debug builds, replace `Release`
with `Debug`. Use `x86` for the solution and `Win32` for the application project.
The test solution targets x64.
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

## Build the x64 installers

Install the Visual Studio Installer Projects extension. Update the version in
`NativeTabBar/NativeTabBar.rc` and both setup projects. Generate new ProductCode
and PackageCode GUIDs for each release and preserve the NativeTabBar UpgradeCode.
Close any running copy from the Release directory. Each setup project rebuilds
the Release application and runs the MSI patch as a post-build step.

~~~powershell
devenv.com NativeTabBar.setup.slnx /Rebuild "Release|x64" /Project NativeTabBar.Setup\NativeTabBar.vdproj /ProjectConfig Release
devenv.com NativeTabBar.setup_en.slnx /Rebuild "Release|x64" /Project NativeTabBar.Setup\NativeTabBar_en.vdproj /ProjectConfig Release
~~~

## Build the x86 installers

From the repository root, run this command with the same Visual Studio prerequisites.

~~~powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File tools/Build-X86Setup.ps1
~~~

The script rebuilds `Release|x86` once and stages the Japanese and English setup
projects under `artifacts/setup-x86/`. Both packages use that executable and an
x86 close helper. Keep each `setup.exe` beside its `Setup.msi` in
`NativeTabBar.Setup/x86/Release` (Japanese) or `NativeTabBar.Setup/x86/Release_en`
(English). Both architectures share the UpgradeCode, so installing either one
replaces the installed NativeTabBar version.

Run each smoke test in its own Windows PowerShell process.

~~~powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File NativeTabBar.Tests/InstallerSmoke.ps1 NativeTabBar.Setup/x86/Release/Setup.msi
powershell.exe -NoProfile -ExecutionPolicy Bypass -File NativeTabBar.Tests/InstallerSmoke.ps1 NativeTabBar.Setup/x86/Release_en/Setup.msi
~~~

## Validate and package the x64 installers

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

## Validate x86 and publish all four packages

Finish the installer smoke tests before starting Explorer integration tests.
Extract both x86 MSIs into separate candidate directories as above. Run
`Invoke-ShellRegression.ps1` with `-ApplicationExecutable` and
`-SuspendRunningApplication` for each distinct x86 executable. If both SHA-256
hashes match, the same passing report covers both. Use `Assert-ShellRegressionEvidence`
from `tools/ShellRegression.Common.ps1` to check each extracted EXE against its report.
Record testing under WOW64 separately from testing on 32-bit Windows.

`Prepare-Release.ps1` packages only x64. In `.local-private/github/v<version>/`,
copy its two ZIPs with `-x64-ja.zip` and `-x64-en.zip` endings. For each x86
language, zip the matching `setup.exe`, `Setup.msi` and `LICENSE` at the archive
root. Use `NativeTabBar-v<version>-x86-ja.zip` and `NativeTabBar-v<version>-x86-en.zip`.
Verify all four ZIPs against the validated packages, generate `SHA256SUMS.txt`
from the four final ZIPs and upload the ZIPs and checksum file together.
Keep setup.exe and Setup.msi together in each language package.
