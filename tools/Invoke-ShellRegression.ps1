[CmdletBinding()]
param(
    # Omit to build an isolated Release payload. For release packaging, pass the exact MSI payload snapshot.
    [string]$ApplicationExecutable,
    [string]$MSBuild,
    [switch]$SuspendRunningApplication,
    [switch]$InteractiveDrag
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'ShellRegression.Common.ps1')
$root = Split-Path -Parent $PSScriptRoot
$runId = [DateTime]::UtcNow.ToString('yyyyMMddTHHmmssZ') + '-' + [guid]::NewGuid().ToString('N')
$evidence = Join-Path $root '.local-private/shell-regression'
$run = Join-Path $evidence $runId
$work = Join-Path $root "artifacts/shell-regression/$runId"
New-Item -ItemType Directory -Path $run,$work -Force | Out-Null
$utf8 = [Text.UTF8Encoding]::new($false)
$report = [ordered]@{schemaVersion=1; status='Failed'; startedUtc=[DateTime]::UtcNow.ToString('o');
    commit=''; sourceFingerprint='';
    applicationSha256=''; applicationExecutable=''; os=[Environment]::OSVersion.VersionString;
    checks=@(); error=''; cleanupErrors=@(); finishedUtc=''}
$owned = New-Object System.Collections.Generic.List[object]
$resume = New-Object System.Collections.Generic.List[string]
$previousWorker = $env:NATIVE_TABBAR_TEST_SHELL_EXECUTABLE
$shell = $null
$desktopLink = $null
$failure = $null
function Invoke-Recorded {
    param([string]$Name, [string]$File, [string[]]$Arguments, [int]$TimeoutSeconds=180)
    $stdout = Join-Path $run "$Name.stdout.log"
    $stderr = Join-Path $run "$Name.stderr.log"
    $quoted = foreach ($value in $Arguments) {
        '"' + [regex]::Replace([regex]::Replace($value, '(\\*)"', '$1$1\"'), '(\\+)$', '$1$1') + '"'
    }
    $start = @{FilePath=$File; PassThru=$true; WindowStyle='Hidden'; RedirectStandardOutput=$stdout; RedirectStandardError=$stderr}
    if ($quoted) { $start.ArgumentList = $quoted -join ' ' }
    $process = Start-Process @start
    $code = -1
    try {
        # Retain the process handle so Windows PowerShell 5.1 preserves ExitCode.
        $null = $process.Handle
        if (-not $process.WaitForExit($TimeoutSeconds * 1000)) {
            # Only the test/build process created above; never terminate Explorer or the user's application.
            $process.Kill(); $process.WaitForExit()
            throw "Timed out: $Name"
        }
        $process.WaitForExit()
        $code = $process.ExitCode
    } finally {
        $log = Join-Path $run "$Name.log"
        [IO.File]::WriteAllText($log, ([IO.File]::ReadAllText($stdout) + "`r`n" + [IO.File]::ReadAllText($stderr)), $utf8)
        $report.checks += [ordered]@{name=$Name; exitCode=$code; log=$log; sha256=(Get-FileHash -LiteralPath $log).Hash}
        $process.Dispose()
    }
    if ($code -ne 0) { throw "$Name failed ($code). See $log" }
    Write-Host "PASS $Name"
}
function Restart-RegressionApplication {
    param([string]$Path)
    $process = Start-Process -FilePath $Path -ArgumentList '--background' -WindowStyle Hidden -PassThru
    try {
        if (-not $process.WaitForInputIdle(10000) -or $process.WaitForExit(500)) {
            throw "Application did not remain running after startup: $Path"
        }
    } finally { $process.Dispose() }
}
function Get-ExplorerViews {
    foreach ($view in @($shell.Windows())) {
        try {
            if ([IO.Path]::GetFileName($view.FullName) -ieq 'explorer.exe' -and $view.HWND) {
                $location = [string]$view.Document.Folder.Self.Path
                # Shell automation exposes the category-context alias; ReadExplorerLocation normalizes it.
                if ($location -ieq '::{26EE0668-A00A-44D7-9371-BEB064C98683}\0') {
                    $location = '::{21EC2020-3AEA-1069-A2DD-08002B30309D}'
                }
                [pscustomobject]@{handle=[long]$view.HWND; location=$location; browser=$view}
            }
        } catch {
            # An Explorer can close while ShellWindows is enumerated.
            Write-Verbose "Skipping an unavailable Shell view: $($_.Exception.Message)"
        }
    }
}
function Open-FixtureExplorer {
    param([string]$LaunchLocation, [string]$ExpectedLocation)
    # Snapshot every Shell window before launch, including views whose location is unavailable.
    $before = @(foreach ($view in @($shell.Windows())) {
        $handle = [long]$view.HWND
        if (-not $handle) { throw 'Cannot identify an existing Shell window. No fixture was launched.' }
        $handle
    })
    Start-Process -FilePath (Join-Path $env:WINDIR 'explorer.exe') -ArgumentList ('/n,"' + $LaunchLocation + '"') | Out-Null
    $deadline = [DateTime]::UtcNow.AddSeconds(20)
    do {
        $found = @(Get-ExplorerViews | Where-Object { $_.handle -notin $before -and $_.location -ieq $ExpectedLocation })
        if ($found.Count -gt 1) { throw 'Ambiguous new Explorer windows; none will be adopted or closed.' }
        if ($found.Count -eq 1) { $owned.Add($found[0]); return $found[0] }
        Start-Sleep -Milliseconds 100
    } while ([DateTime]::UtcNow -lt $deadline)
    throw "Dedicated Explorer did not become ready: $ExpectedLocation"
}
try {
    $report.sourceFingerprint = Get-ShellRegressionFingerprint $root
    $report.commit = (& git -C $root rev-parse HEAD)
    if ($LASTEXITCODE -ne 0) { throw 'Cannot read source commit.' }
    if (-not [Environment]::UserInteractive) { throw 'An unlocked interactive Windows desktop is required.' }
    if ([Security.Principal.WindowsPrincipal]::new([Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        throw 'Run as the normal desktop user, not as administrator.'
    }
    $sessionId = (Get-Process -Id $PID).SessionId
    $running = @(Get-CimInstance Win32_Process -Filter "Name='NativeTabBar.exe' AND SessionId=$sessionId" | Where-Object { $_.CommandLine -notmatch '--native-(shell-operation|query-location)' })
    if ($running.Count -and -not $SuspendRunningApplication) {
        throw 'Exit NativeTabBar first, or use -SuspendRunningApplication for graceful shutdown and restart. No process was stopped.'
    }
    foreach ($path in @($running.ExecutablePath | Sort-Object -Unique)) {
        if (-not $path) { throw 'Cannot identify the running NativeTabBar executable.' }
        $resume.Add($path)
        Invoke-Recorded 'suspend-application' $path @('--native-setup-close') 20
    }
    $deadline = [DateTime]::UtcNow.AddSeconds(20)
    while (@(Get-Process NativeTabBar -ErrorAction SilentlyContinue | Where-Object SessionId -eq $sessionId).Count) {
        if ([DateTime]::UtcNow -ge $deadline) { throw 'NativeTabBar has not exited; no forced termination was attempted.' }
        Start-Sleep -Milliseconds 100
    }
    if (-not $MSBuild) {
        $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
        $installation = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
        if ($LASTEXITCODE -ne 0 -or -not $installation) { throw 'C++ build tools were not found.' }
        $MSBuild = Join-Path $installation 'MSBuild/Current/Bin/MSBuild.exe'
    }
    $toolset = if ((Get-Item -LiteralPath $MSBuild).VersionInfo.FileMajorPart -ge 18) {'v145'} else {'v143'}
    $report.toolset = $toolset
    $env:NATIVE_TABBAR_TEST_SHELL_EXECUTABLE = $null
    Invoke-Recorded 'build-tests' $MSBuild @((Join-Path $root 'NativeTabBar.Tests/NativeTabBar.Tests.vcxproj'), '/t:Rebuild', '/p:Configuration=Release', '/p:Platform=x64', "/p:PlatformToolset=$toolset", "/p:OutDir=$work\tests\", "/p:IntDir=$work\obj-tests\", '/v:minimal', '/nologo')
    Invoke-Recorded 'build-debug' $MSBuild @((Join-Path $root 'NativeTabBar/NativeTabBar.vcxproj'), '/t:Rebuild', '/p:Configuration=Debug', '/p:Platform=x64', "/p:PlatformToolset=$toolset", "/p:OutDir=$work\debug\", "/p:IntDir=$work\obj-debug\", '/v:minimal', '/nologo')
    if (-not $ApplicationExecutable) {
        Invoke-Recorded 'build-release' $MSBuild @((Join-Path $root 'NativeTabBar/NativeTabBar.vcxproj'), '/t:Rebuild', '/p:Configuration=Release', '/p:Platform=x64', "/p:PlatformToolset=$toolset", "/p:OutDir=$work\release\", "/p:IntDir=$work\obj-release\", '/v:minimal', '/nologo')
        $ApplicationExecutable = Join-Path $work 'release/NativeTabBar.exe'
    }
    $ApplicationExecutable = (Get-Item -LiteralPath $ApplicationExecutable).FullName
    # Retain the exact payload even when an MSI was extracted into disposable storage.
    $report.applicationSha256 = (Get-FileHash -LiteralPath $ApplicationExecutable).Hash
    $report.applicationExecutable = Join-Path $run 'NativeTabBar.exe'
    Copy-Item -LiteralPath $ApplicationExecutable -Destination $report.applicationExecutable
    if (Test-Path -LiteralPath "$ApplicationExecutable.config") {
        Copy-Item -LiteralPath "$ApplicationExecutable.config" -Destination ($report.applicationExecutable + '.config')
    }
    $tests = Join-Path $work 'tests/NativeTabBar.Tests.exe'
    Invoke-Recorded 'unit-tests' $tests @()
    $report.testExecutableSha256 = (Get-FileHash -LiteralPath $tests).Hash
    $env:NATIVE_TABBAR_TEST_SHELL_EXECUTABLE = $ApplicationExecutable
    $fixture = Join-Path $work 'SelectionFixture'
    New-Item -ItemType Directory -Path $fixture | Out-Null
    foreach ($name in @('A.txt','B.txt','C.txt')) { [IO.File]::WriteAllText((Join-Path $fixture $name), $name, $utf8) }
    # The desktop-only policy requires a real desktop shortcut for cached-host reuse.
    $candidateLink = Join-Path ([Environment]::GetFolderPath('DesktopDirectory')) ('NativeTabBar-regression-' + [guid]::NewGuid().ToString('N') + '.lnk')
    # Reserve the name exclusively before taking cleanup ownership.
    [IO.File]::Open($candidateLink, [IO.FileMode]::CreateNew).Dispose()
    $desktopLink = $candidateLink
    $shortcutShell = New-Object -ComObject WScript.Shell
    $shortcut = $shortcutShell.CreateShortcut($desktopLink)
    $shortcut.TargetPath = $fixture
    $shortcut.Save()
    $shell = New-Object -ComObject Shell.Application
    $lastCloseHost = Open-FixtureExplorer $fixture $fixture
    Invoke-Recorded 'last-tab-close' $tests @('--live-last-close', [string]$lastCloseHost.handle, $fixture) 45
    foreach ($suffix in '', '-no-location') {
        $desktopFixture = New-Item -ItemType Directory -Path (Join-Path ([Environment]::GetFolderPath('DesktopDirectory')) ('NativeTabBar-delete-test-' + [guid]::NewGuid().ToString('N')))
        try {
            $deleteHost = Open-FixtureExplorer $desktopFixture.FullName $desktopFixture.FullName
            Invoke-Recorded "selected-folder-deleted$suffix" $tests @('--live-last-close', [string]$deleteHost.handle, $desktopFixture.FullName, "--delete-selected$suffix") 45
        } finally {
            if ([IO.Directory]::Exists($desktopFixture.FullName)) { [IO.Directory]::Delete($desktopFixture.FullName, $false) }
        }
    }
    $missingNeighbor = Join-Path $fixture 'DeletedNeighbor'
    $normalClose = Open-FixtureExplorer $fixture $fixture
    Invoke-Recorded 'deleted-neighbor-normal-close' $tests @('--live-last-close', [string]$normalClose.handle, $fixture, $missingNeighbor) 45
    $hostView = Open-FixtureExplorer $fixture $fixture
    $detachFolder = (New-Item -ItemType Directory -Path (Join-Path $work 'DetachFixture')).FullName
    try {
        Invoke-Recorded 'detach-overlap' $tests @('--live-detach-overlap', [string]$hostView.handle, $detachFolder) 45
    } finally {
        $detached = @(Get-ExplorerViews | Where-Object location -ieq $detachFolder)
        if ($detached.Count -eq 1) { $owned.Add($detached[0]) }
    }
    if ($detached.Count -ne 1) { throw 'Expected one independent Explorer at the dedicated detach fixture.' }
    $sourceView = Open-FixtureExplorer $fixture $fixture
    $document = $hostView.browser.Document
    $document.SelectItem($document.Folder.ParseName('A.txt'), 21)
    Invoke-Recorded 'external-first-host' $tests @('--live-external-first-host', [string]$hostView.handle, [string]$sourceView.handle, $fixture) 45
    Invoke-Recorded 'selection' $tests @('--live-selection', [string]$hostView.handle, $fixture, [string]$sourceView.handle) 45
    # The selection regression restores A. Clear only the fixture selection for absorption.
    $document.SelectItem($document.Folder.ParseName('A.txt'), 0)
    Invoke-Recorded 'folder-absorption' $tests @('--live-absorption', [string]$hostView.handle, [string]$sourceView.handle, $fixture) 45
    if ($InteractiveDrag) {
        $dragSource = Open-FixtureExplorer $fixture $fixture
        Write-Host 'Drag the upper SelectionFixture window by its title bar to the rightmost absorption box within 90 seconds.'
        Invoke-Recorded 'drag-absorption' $tests @('--live-drag-absorption', [string]$hostView.handle, [string]$dragSource.handle, $fixture) 120
    }
    foreach ($mode in @('add','reuse')) {
        $externalSource = Open-FixtureExplorer $fixture $fixture
        $externalSource.browser.Document.SelectItem($externalSource.browser.Document.Folder.ParseName('A.txt'), 21)
        $diagnosticKeys = @('NATIVE_TABBAR_DIAGNOSTICS','NATIVE_TABBAR_DIAGNOSTIC_DIRECTORY','NATIVE_TABBAR_DIAGNOSTIC_PATHS')
        $previousDiagnostics = @{}
        foreach ($key in $diagnosticKeys) { $previousDiagnostics[$key] = [Environment]::GetEnvironmentVariable($key, 'Process') }
        try {
            $diagnostics = Join-Path $run "external-independence-$mode"
            New-Item -ItemType Directory -Path $diagnostics -Force | Out-Null
            $env:NATIVE_TABBAR_DIAGNOSTICS = '1'
            $env:NATIVE_TABBAR_DIAGNOSTIC_DIRECTORY = $diagnostics
            $env:NATIVE_TABBAR_DIAGNOSTIC_PATHS = $null
            Invoke-Recorded "external-independence-$mode" $tests @('--live-external-independence', [string]$hostView.handle, [string]$externalSource.handle, $fixture, $mode) 45
        } finally {
            foreach ($key in $diagnosticKeys) { [Environment]::SetEnvironmentVariable($key, $previousDiagnostics[$key], 'Process') }
        }
        $document.SelectItem($document.Folder.ParseName('A.txt'), 0)
    }
    $controlPanel = '::{21EC2020-3AEA-1069-A2DD-08002B30309D}'
    $cpHost = Open-FixtureExplorer 'shell:::{26EE0668-A00A-44D7-9371-BEB064C98683}\0' $controlPanel
    $specialClose = Open-FixtureExplorer 'shell:::{26EE0668-A00A-44D7-9371-BEB064C98683}\0' $controlPanel
    Invoke-Recorded 'deleted-neighbor-special-close' $tests @('--live-last-close', [string]$specialClose.handle, $controlPanel, $missingNeighbor) 45
    $cpSource = Open-FixtureExplorer 'shell:::{26EE0668-A00A-44D7-9371-BEB064C98683}\0' $controlPanel
    Invoke-Recorded 'control-panel-absorption' $tests @('--live-absorption', [string]$cpHost.handle, [string]$cpSource.handle, $controlPanel) 45
    Invoke-Recorded 'cached-normal-reuse' $tests @('--live-cached-normal', [string]$cpHost.handle, [string]$hostView.handle, $fixture) 45
    $cpFirst = Open-FixtureExplorer 'shell:::{26EE0668-A00A-44D7-9371-BEB064C98683}\0' $controlPanel
    $cpLater = Open-FixtureExplorer 'shell:::{26EE0668-A00A-44D7-9371-BEB064C98683}\0' $controlPanel
    $cpThird = Open-FixtureExplorer 'shell:::{26EE0668-A00A-44D7-9371-BEB064C98683}\0' $controlPanel
    Invoke-Recorded 'control-panel-desktop-burst' $tests @('--live-desktop-burst', [string]$cpHost.handle, [string]$cpFirst.handle, [string]$cpLater.handle, [string]$cpThird.handle, $controlPanel) 45
    # Retain the earlier hosts: namespace closure must also complete after a sequence of Shell operations.
    foreach ($special in @(
        @('this-pc-absorption', '::{20D04FE0-3AEA-1069-A2D8-08002B30309D}'),
        @('recycle-bin-absorption', '::{645FF040-5081-101B-9F08-00AA002F954E}'),
        @('network-absorption', '::{F02C1A0D-BE21-4350-88B0-7367FC96EF3C}')
    )) {
        $specialHost = Open-FixtureExplorer ('shell:' + $special[1]) $special[1]
        $specialSource = Open-FixtureExplorer ('shell:' + $special[1]) $special[1]
        Invoke-Recorded $special[0] $tests @('--live-absorption', [string]$specialHost.handle, [string]$specialSource.handle, $special[1]) 45
    }
    if ($report.sourceFingerprint -ne (Get-ShellRegressionFingerprint $root) -or
        $report.applicationSha256 -ne (Get-FileHash -LiteralPath $ApplicationExecutable).Hash -or
        $report.applicationSha256 -ne (Get-FileHash -LiteralPath $report.applicationExecutable).Hash) {
        throw 'Source or payload changed during regression. Rerun without concurrent edits/builds.'
    }
    $report.status = 'Passed'
} catch {
    $failure = $_
    $report.error = $_.Exception.Message
} finally {
    $env:NATIVE_TABBAR_TEST_SHELL_EXECUTABLE = $previousWorker
    foreach ($entry in $owned) {
        try {
            $current = @(Get-ExplorerViews | Where-Object handle -eq $entry.handle)
            if ($current.Count) {
                if ($current[0].location -ine $entry.location) { throw 'Fixture window navigated elsewhere; left open.' }
                $entry.browser.Quit()
            }
        } catch { $report.cleanupErrors += $_.Exception.Message }
    }
    if ($desktopLink -and (Test-Path -LiteralPath $desktopLink)) {
        try { Remove-Item -LiteralPath $desktopLink -ErrorAction Stop }
        catch { $report.cleanupErrors += "Desktop shortcut cleanup failed: $($_.Exception.Message)" }
    }
    foreach ($path in $resume) {
        try { Restart-RegressionApplication $path }
        catch { $report.cleanupErrors += "Application restart failed: $($_.Exception.Message)" }
    }
    if ($report.cleanupErrors.Count) { $report.status = 'Failed' }
    $report.finishedUtc = [DateTime]::UtcNow.ToString('o')
    $json = $report | ConvertTo-Json -Depth 8
    [IO.File]::WriteAllText((Join-Path $run 'result.json'), $json, $utf8)
    # Overwrite even on failure; a previous green run must not hide the latest failure.
    [IO.File]::WriteAllText((Join-Path $evidence 'latest.json'), $json, $utf8)
    Write-Host "Evidence: $run\result.json"
}
if ($failure) { throw $failure }
if ($report.status -ne 'Passed') { throw 'Cleanup/restart was incomplete; inspect result.json.' }
Assert-ShellRegressionEvidence -Root $root -Report (Join-Path $run 'result.json') -Executable $ApplicationExecutable
Write-Host 'PASS Shell regression. Installer acceptance remains separate.'
if (-not $InteractiveDrag) { Write-Host 'Manual drag gesture skipped. Use -InteractiveDrag to include it.' }
