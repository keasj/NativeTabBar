$ErrorActionPreference = 'Stop'
$source = [IO.File]::ReadAllText((Join-Path $PSScriptRoot '../tools/Invoke-ShellRegression.ps1'))
$begin = $source.IndexOf('function Invoke-Recorded {')
$end = $source.IndexOf('function Get-ExplorerViews {')
. ([scriptblock]::Create($source.Substring($begin, $end - $begin)))
$run = Join-Path $PSScriptRoot ('../artifacts/recorded-process-tests/' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $run -Force | Out-Null
$utf8 = [Text.UTF8Encoding]::new($false)
$report = @{checks=@()}
foreach ($expected in @(0, 7)) {
    $failed = $false
    try { Invoke-Recorded "exit-$expected" (Get-Process -Id $PID).Path @('-NoProfile','-Command', "[Console]::Out.WriteLine('output'); [Console]::Error.WriteLine('error'); exit $expected") }
    catch { $failed = $true }
    $check = $report.checks[-1]
    if ($null -eq $check.exitCode -or $check.exitCode -ne $expected -or $failed -ne ($expected -ne 0)) {
        throw "Incorrect exit status for $expected"
    }
    $log = [IO.File]::ReadAllText($check.log)
    if (-not $log.Contains('output') -or -not $log.Contains('error') -or
        $check.sha256 -ne (Get-FileHash $check.log).Hash) { throw 'Incomplete recorded output' }
    Write-Output "PASS recorded exit $expected and output"
}
$timedOut = $false
try { Invoke-Recorded 'timeout' (Get-Process -Id $PID).Path @('-NoProfile','-Command','Start-Sleep -Seconds 30') -TimeoutSeconds 1 }
catch { $timedOut = $_.Exception.Message -eq 'Timed out: timeout' }
if (-not $timedOut -or $report.checks[-1].exitCode -ne -1) { throw 'Timeout was not recorded as failure' }
Write-Output 'PASS recorded timeout'

& {
    function Start-Process($FilePath, $ArgumentList, $WindowStyle, [switch]$PassThru) {
        if ($FilePath -ne 'original.exe' -or $ArgumentList -ne '--background' -or !$PassThru) { throw 'Wrong restart request' }
        $process = [pscustomobject]@{scenario=$scenario}
        $process | Add-Member ScriptMethod WaitForInputIdle { param($ms) return $ms -eq 10000 -and $this.scenario -ne 'startup-timeout' }
        $process | Add-Member ScriptMethod WaitForExit { param($ms) return $this.scenario -eq 'early-exit' }
        $process | Add-Member ScriptMethod Dispose {}
        return $process
    }
    foreach ($scenario in @('ready','early-exit','startup-timeout')) {
        $failed = $false
        try { Restart-RegressionApplication 'original.exe' } catch { $failed = $true }
        if ($failed -ne ($scenario -ne 'ready')) { throw "Incorrect restart result: $scenario" }
    }
}
Write-Output 'PASS restart readiness, early exit and startup timeout'

# Exercise shortcut creation and its finally block in a private desktop fixture.
$begin = $source.IndexOf('    # The desktop-only policy')
$end = $source.IndexOf('    $shell = New-Object -ComObject Shell.Application', $begin)
$create = $source.Substring($begin, $end - $begin).Replace("[Environment]::GetFolderPath('DesktopDirectory')", '$run').Replace("[guid]::NewGuid().ToString('N')", "'fixture'")
$begin = $source.IndexOf('    if ($desktopLink -and')
$end = $source.IndexOf('    foreach ($path in $resume)', $begin)
$cleanup = [scriptblock]::Create($source.Substring($begin, $end - $begin))
$fixture = $run
$link = Join-Path $run 'NativeTabBar-regression-fixture.lnk'
foreach ($collision in @($false, $true)) {
    $desktopLink = $null
    if ($collision) { [IO.File]::WriteAllText($link, 'existing') }
    $failed = $false
    try { . ([scriptblock]::Create($create)) }
    catch { $failed = $true }
    finally { . $cleanup }
    if ($failed -ne $collision) { throw 'Unexpected shortcut creation result.' }
    if ($collision) {
        if (!(Test-Path -LiteralPath $link) -or [IO.File]::ReadAllText($link) -ne 'existing') {
            throw 'Shortcut cleanup changed the pre-existing file.'
        }
    } elseif (Test-Path -LiteralPath $link) { throw 'Owned shortcut was not cleaned up.' }
}
Write-Output 'PASS shortcut ownership on success and collision'
