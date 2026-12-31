param(
    [Parameter(Mandatory=$true)][ValidatePattern('^\d+\.\d+\.\d+\.\d+$')][string]$Version,
    [string]$ExpectedExecutable = (Join-Path $PSScriptRoot '..\NativeTabBar\Release\NativeTabBar.exe'),
    [string]$ExpectedJapaneseExecutable = $ExpectedExecutable,
    [string]$ShellValidationReport = (Join-Path $PSScriptRoot '..\.local-private\shell-regression\latest.json'),
    [string]$JapaneseShellValidationReport = $ShellValidationReport
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
. (Join-Path $PSScriptRoot 'ShellRegression.Common.ps1')
Assert-ShellRegressionEvidence -Root $root -Report $ShellValidationReport -Executable $ExpectedExecutable
Assert-ShellRegressionEvidence -Root $root -Report $JapaneseShellValidationReport -Executable $ExpectedJapaneseExecutable
$destination = Join-Path $root ".local-private/releases/v$Version"
$staging = Join-Path $root ("artifacts/package-validation/" + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Force $staging | Out-Null
$expectedMsiVersion = ($Version.Split('.')[0..2] -join '.')
$payloads = @{}
# Each setup pre-build rebuilds the executable; PE timestamps may differ.
# Compare each package with the snapshot from its own completed build.
$expectedHashes = @{}
foreach ($entry in @{ja=$ExpectedJapaneseExecutable; en=$ExpectedExecutable}.GetEnumerator()) {
    $expectedFile = Get-Item -LiteralPath $entry.Value
    if ($expectedFile.VersionInfo.FileVersion -ne $Version) { throw 'Expected executable version does not match the release.' }
    $expectedHashes[$entry.Key] = (Get-FileHash -LiteralPath $expectedFile.FullName -Algorithm SHA256).Hash
}
$installer = New-Object -ComObject WindowsInstaller.Installer
try {
    foreach ($language in @('ja','en')) {
        $folder = if ($language -eq 'ja') { 'Release' } else { 'Release_en' }
        $source = Join-Path $root "NativeTabBar.Setup/$folder"
        # Validate the same private copies that will be included in the ZIP.
        $package = Join-Path $staging "$language-package"
        New-Item -ItemType Directory -Path $package | Out-Null
        $msi = Join-Path $package 'Setup.msi'
        $launcher = Join-Path $package 'setup.exe'
        Copy-Item -LiteralPath (Join-Path $source 'Setup.msi') -Destination $msi
        Copy-Item -LiteralPath (Join-Path $source 'setup.exe') -Destination $launcher
        $bytes = [IO.File]::ReadAllBytes($launcher)
        $embedded = [Text.Encoding]::UTF8.GetString($bytes) + [Text.Encoding]::Unicode.GetString($bytes)
        if ($embedded -notmatch 'Name="Setup.msi"') { throw "Unexpected launcher MSI name: $launcher" }
        $db = $installer.OpenDatabase($msi, 0)
        try {
            $expectedLanguage = if ($language -eq 'ja') { '1041' } else { '1033' }
            foreach ($property in 'ProductVersion','ProductLanguage') {
                $view = $db.OpenView("SELECT ``Value`` FROM ``Property`` WHERE ``Property``='$property'")
                try {
                    $view.Execute()
                    try {
                        $record = $view.Fetch()
                        try {
                            $value = if ($null -ne $record) { $record.StringData(1) }
                        } finally {
                            if ($null -ne $record) { [void][Runtime.InteropServices.Marshal]::ReleaseComObject($record) }
                        }
                    } finally { $view.Close() }
                } finally {
                    # Close ends the query, but the COM view still holds the MSI open.
                    [void][Runtime.InteropServices.Marshal]::ReleaseComObject($view)
                }
                if ($property -eq 'ProductVersion' -and $value -ne $expectedMsiVersion) { throw "Wrong MSI version: $msi" }
                if ($property -eq 'ProductLanguage' -and $value -ne $expectedLanguage) { throw "Wrong MSI language: $msi" }
            }
        } finally { [Runtime.InteropServices.Marshal]::ReleaseComObject($db) | Out-Null }
        $extract = Join-Path $staging $language
        $log = Join-Path $staging "$language.log"
        $process = Start-Process msiexec.exe -ArgumentList @('/a',('"'+$msi+'"'),'/qn',('TARGETDIR="'+$extract+'"'),'/l*v',('"'+$log+'"')) -PassThru -WindowStyle Hidden
        $process.WaitForExit()
        if ($process.ExitCode -ne 0) { throw "MSI extraction failed ($($process.ExitCode)): $log" }
        $payload = @(Get-ChildItem $extract -Recurse -Filter NativeTabBar.exe)
        if ($payload.Count -ne 1 -or $payload[0].VersionInfo.FileVersion -ne $Version) { throw "Wrong payload version: $msi" }
        $actualHash = (Get-FileHash -LiteralPath $payload[0].FullName -Algorithm SHA256).Hash
        if ($actualHash -ne $expectedHashes[$language]) { throw "Stale or different $language payload: $msi" }
        $payloads[$language] = $payload[0].FullName
        Copy-Item (Join-Path $root 'LICENSE') $package
    }
} finally { [Runtime.InteropServices.Marshal]::ReleaseComObject($installer) | Out-Null }
# Recheck before publishing after MSI extraction.
Assert-ShellRegressionEvidence -Root $root -Report $ShellValidationReport -Executable $ExpectedExecutable
Assert-ShellRegressionEvidence -Root $root -Report $JapaneseShellValidationReport -Executable $ExpectedJapaneseExecutable
$config = $payloads['en'] + '.config'
$runId = [guid]::NewGuid().ToString('N')
$ready = Join-Path $staging "ready-$runId"
New-Item -ItemType Directory -Force $ready | Out-Null
foreach ($language in @('ja','en')) {
    $package = Join-Path $staging "$language-package"
    $target = Join-Path $ready $language
    New-Item -ItemType Directory -Force $target | Out-Null
    Copy-Item (Join-Path $package '*') $target -Force
    Compress-Archive -Path (Join-Path $package '*') -DestinationPath (Join-Path $ready "NativeTabBar-v$Version-$language.zip") -Force
    Write-Output "$language payload SHA256=$((Get-FileHash $payloads[$language]).Hash)"
}
Copy-Item $payloads['en'] (Join-Path $ready 'NativeTabBar.exe') -Force
if (Test-Path -LiteralPath $config) { Copy-Item $config (Join-Path $ready 'NativeTabBar.exe.config') -Force }
Copy-Item (Join-Path $root 'LICENSE') $ready -Force
$manifest = Get-ChildItem $ready -Recurse -File | Where-Object Name -ne 'SHA256SUMS.txt' | Sort-Object FullName | ForEach-Object {
    (Get-FileHash $_.FullName).Hash + '  ' + $_.FullName.Substring($ready.Length + 1)
}
[IO.File]::WriteAllLines((Join-Path $ready 'SHA256SUMS.txt'), $manifest, [Text.UTF8Encoding]::new($false))

# Serialize the directory switch and recover an interrupted previous switch.
$parent = Split-Path -Parent $destination
[IO.Directory]::CreateDirectory($parent) | Out-Null
$lock = [IO.FileStream]::new("$destination.publish.lock", [IO.FileMode]::OpenOrCreate,
    [IO.FileAccess]::ReadWrite, [IO.FileShare]::None, 1, [IO.FileOptions]::DeleteOnClose)
try {
    $previous = Join-Path $parent ("previous-" + (Split-Path -Leaf $destination))
    if ([IO.Directory]::Exists($previous) -and ![IO.Directory]::Exists($destination)) {
        [IO.Directory]::Move($previous, $destination)
    }
    if (Test-Path -LiteralPath $destination) {
        $expected = @('NativeTabBar.exe','LICENSE','SHA256SUMS.txt')
        if (Test-Path -LiteralPath $config) { $expected += 'NativeTabBar.exe.config' }
        foreach ($language in @('ja','en')) {
            $expected += "NativeTabBar-v$Version-$language.zip"
            foreach ($file in Get-ChildItem -LiteralPath (Join-Path $staging "$language-package") -File) {
                $expected += Join-Path $language $file.Name
            }
        }
        foreach ($file in Get-ChildItem -LiteralPath $destination -Recurse -File -Force) {
            if ($file.FullName.Substring($destination.Length + 1) -notin $expected) {
                throw "Unexpected existing release file: $($file.FullName)"
            }
        }
    }
    $replacing = [IO.Directory]::Exists($destination)
    if ($replacing) {
        if ([IO.Directory]::Exists($previous)) {
            [IO.Directory]::Move($previous, (Join-Path $parent "previous-v$Version-$runId"))
        }
        [IO.Directory]::Move($destination, $previous)
    }
    try {
        [IO.Directory]::Move($ready, $destination)
    } catch {
        if ($replacing) { [IO.Directory]::Move($previous, $destination) }
        throw
    }
} finally { $lock.Dispose() }
Write-Output "Release package: $destination"
