$ErrorActionPreference = 'Stop'
$source = [IO.File]::ReadAllText((Join-Path $PSScriptRoot '../tools/Prepare-Release.ps1'))
$gate = 'Assert-ShellRegressionEvidence -Root $root -Report $JapaneseShellValidationReport -Executable $ExpectedJapaneseExecutable'
$lastGate = $source.LastIndexOf($gate)
if ($lastGate -lt 0) { throw 'Missing publication boundary.' }
$publish = [scriptblock]::Create($source.Substring($lastGate + $gate.Length))
$Version = '1.0.0.0'
$root = Join-Path $PSScriptRoot ('../artifacts/release-output-tests/' + [guid]::NewGuid().ToString('N'))
$root = [IO.Path]::GetFullPath($root)
$pathsStart = $source.IndexOf('$destination = Join-Path')
$pathsEnd = $source.IndexOf('$expectedMsiVersion =', $pathsStart)
. ([scriptblock]::Create($source.Substring($pathsStart, $pathsEnd - $pathsStart)))
if ($destination -ne (Join-Path $root ".local-private/releases/v$Version")) {
    throw 'Release output must be outside disposable storage.'
}
$payloads = @{}
[IO.File]::WriteAllText((Join-Path $root 'LICENSE'), 'fixture')
# Exercise the production MSI checks against private property-only databases.
$begin = $source.IndexOf('        $db = $installer.OpenDatabase')
$end = $source.IndexOf('        $extract = ', $begin)
$validateMsi = [scriptblock]::Create($source.Substring($begin, $end - $begin))
$installer = New-Object -ComObject WindowsInstaller.Installer
$expectedMsiVersion = '1.0.0'
# Windows PowerShell 5.1 Compress-Archive needs an exclusive read handle.
# Probe immediately, before garbage collection can hide a leaked MSI view.
function Assert-MsiUnlocked($Path) {
    $stream = [IO.File]::Open($Path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::None)
    $stream.Dispose()
}
foreach ($lcid in @(1041, 1033)) {
    $msi = Join-Path $root "$lcid.msi"
    $db = $installer.OpenDatabase($msi, 3)
    foreach ($sql in @('CREATE TABLE `Property` (`Property` CHAR(72) NOT NULL, `Value` CHAR(0) NOT NULL PRIMARY KEY `Property`)',
        "INSERT INTO Property (Property, Value) VALUES ('ProductVersion', '$expectedMsiVersion')",
        "INSERT INTO Property (Property, Value) VALUES ('ProductLanguage', '$lcid')")) {
        $view = $db.OpenView($sql)
        $view.Execute()
        $view.Close()
        [Runtime.InteropServices.Marshal]::ReleaseComObject($view) | Out-Null
    }
    $db.Commit()
    [Runtime.InteropServices.Marshal]::ReleaseComObject($db) | Out-Null
    foreach ($language in @('ja','en')) {
        $rejected = $false
        try { & $validateMsi } catch {
            if ($_.Exception.Message -notlike 'Wrong MSI language:*') { throw }
            $rejected = $true
        }
        Assert-MsiUnlocked $msi
        if ($rejected -ne (($language -eq 'ja') -ne ($lcid -eq 1041))) {
            throw "Wrong language validation result for $language / $lcid."
        }
    }
}
Write-Output 'PASS MSI language matches the package destination'
& {
    $msi = Join-Path $root '1041.msi'
    $language = 'ja'
    $expectedMsiVersion = '9.9.9'
    try { & $validateMsi; throw 'Wrong MSI version accepted.' } catch {
        if ($_.Exception.Message -notlike 'Wrong MSI version:*') { throw }
    }
    Assert-MsiUnlocked $msi
}
Write-Output 'PASS MSI unlocked after validation and version/language rejection'
# Run the packaging loop against real, private MSI property databases. Stand in
# for administrative extraction with a versioned PE file; no MSI is installed.
$loopStart = $source.IndexOf("    foreach (`$language in @('ja','en'))")
$loopEnd = $source.IndexOf('} finally { [Runtime.InteropServices.Marshal]::ReleaseComObject($installer)', $loopStart)
$packageInputs = [scriptblock]::Create($source.Substring($loopStart, $loopEnd - $loopStart))
$fixtureExe = [System.Management.Automation.PSObject].Assembly.Location
$fixtureHash = (Get-FileHash -LiteralPath $fixtureExe).Hash
$expectedHashes = @{ja=$fixtureHash; en=$fixtureHash}
$inputHashes = @{}
foreach ($language in @('ja','en')) {
    $folder = if ($language -eq 'ja') { 'Release' } else { 'Release_en' }
    $lcid = if ($language -eq 'ja') { 1041 } else { 1033 }
    $inputDirectory = Join-Path $root "NativeTabBar.Setup/$folder"
    New-Item -ItemType Directory -Path $inputDirectory | Out-Null
    Copy-Item -LiteralPath (Join-Path $root "$lcid.msi") -Destination (Join-Path $inputDirectory 'Setup.msi')
    [IO.File]::WriteAllText((Join-Path $inputDirectory 'setup.exe'), "$language " + 'Name="Setup.msi"')
    foreach ($name in @('Setup.msi','setup.exe')) {
        $inputHashes["$language/$name"] = (Get-FileHash -LiteralPath (Join-Path $inputDirectory $name)).Hash
    }
}
& {
    function Start-Process($FilePath, $ArgumentList, [switch]$PassThru, $WindowStyle) {
        if ($FilePath -ne 'msiexec.exe' -or $ArgumentList[0] -ne '/a') { throw 'Unexpected extraction command.' }
        $inputMsi = $ArgumentList[1].Trim('"')
        if ((Get-FileHash -LiteralPath $inputMsi).Hash -ne $inputHashes["$language/Setup.msi"]) {
            throw 'Unexpected MSI supplied for extraction.'
        }
        $targetDirectory = $ArgumentList[3].Substring('TARGETDIR='.Length).Trim('"')
        New-Item -ItemType Directory -Path $targetDirectory | Out-Null
        Copy-Item -LiteralPath $fixtureExe -Destination (Join-Path $targetDirectory 'NativeTabBar.exe')
        $process = [pscustomobject]@{ExitCode=0}
        $process | Add-Member ScriptMethod WaitForExit {}
        return $process
    }
    function Get-FileHash($LiteralPath, $Algorithm='SHA256') {
        $hash = Microsoft.PowerShell.Utility\Get-FileHash -LiteralPath $LiteralPath -Algorithm $Algorithm
        if ($LiteralPath -eq (Join-Path (Join-Path $staging $language) 'NativeTabBar.exe')) {
            # Model a new setup build immediately after the extracted payload is hashed.
            Assert-MsiUnlocked (Join-Path $package 'Setup.msi')
            foreach ($name in @('Setup.msi','setup.exe')) {
                [IO.File]::WriteAllText((Join-Path $source $name), "new build $language/$name")
            }
        }
        return $hash
    }
    $Version = (Get-Item -LiteralPath $fixtureExe).VersionInfo.FileVersion
    & $packageInputs
}
& $publish
foreach ($language in @('ja','en')) {
    $unzipped = Join-Path $root "unzip-$language"
    Expand-Archive -LiteralPath (Join-Path $destination "NativeTabBar-v$Version-$language.zip") -DestinationPath $unzipped
    $folder = if ($language -eq 'ja') { 'Release' } else { 'Release_en' }
    foreach ($name in @('Setup.msi','setup.exe')) {
        $key = "$language/$name"
        if ([IO.File]::ReadAllText((Join-Path $root "NativeTabBar.Setup/$folder/$name")) -ne "new build $key") {
            throw "Source replacement did not run for $key"
        }
        if ((Get-FileHash -LiteralPath (Join-Path $unzipped $name)).Hash -ne $inputHashes[$key]) {
            throw "Published ZIP contains the replacement $key"
        }
    }
}
Write-Output 'PASS both ZIPs retain the validated MSI and launcher after source replacement'
$firstHash = (Get-FileHash (Join-Path $destination 'SHA256SUMS.txt')).Hash
& $publish
$backup = Join-Path $root ".local-private/releases/previous-v$Version/SHA256SUMS.txt"
if (!(Test-Path -LiteralPath $backup)) { throw 'Release recovery copy is not in private storage.' }
$manifest = Join-Path $destination 'SHA256SUMS.txt'
$original = (Get-FileHash $manifest).Hash
foreach ($name in @('NativeTabBar.exe.config','ja/obsolete.txt')) {
    $stale = Join-Path $destination $name
    [IO.File]::WriteAllText($stale, 'preserve existing file')
    $rejected = $false
    try { & $publish } catch { $rejected = $_.Exception.Message.Contains([IO.Path]::GetFileName($stale)) }
    if (-not $rejected -or (Get-FileHash $manifest).Hash -ne $original -or
        [IO.File]::ReadAllText($stale) -ne 'preserve existing file') { throw "Stale output accepted or modified: $name" }
    [IO.File]::Delete($stale)
}
Write-Output 'PASS clean publication, repeat publication and stale output rejection'

# Fail during assembly after changing the Japanese input.
[IO.File]::WriteAllText((Join-Path $staging 'ja-package/Setup.msi'), 'replacement')
$payloads['en'] = Join-Path $staging 'missing.exe'
$oldJapaneseHash = (Get-FileHash (Join-Path $destination 'ja/Setup.msi')).Hash
$failed = $false
try { & $publish } catch { $failed = $true }
if (-not $failed -or (Get-FileHash $manifest).Hash -ne $original -or
    (Get-FileHash (Join-Path $destination 'ja/Setup.msi')).Hash -ne $oldJapaneseHash) {
    throw 'Failed assembly changed the published release.'
}
Write-Output 'PASS failed assembly preserves previous release'

# Simulate cleanup by taking just this fixture's disposable directory offline.
[IO.Directory]::Move((Join-Path $root 'artifacts'), (Join-Path $root 'offline'))
if ((Get-FileHash -LiteralPath $manifest).Hash -ne $original -or
    (Get-FileHash -LiteralPath $backup).Hash -ne $firstHash) {
    throw 'Removing disposable output invalidated the release or its recovery copy.'
}
Write-Output 'PASS current and previous releases survive artifacts cleanup'
