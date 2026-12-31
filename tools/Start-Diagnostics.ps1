[CmdletBinding()]
param(
    [string]$ApplicationExecutable,
    [switch]$SuspendRunningApplication
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
. (Join-Path $PSScriptRoot 'ShellRegression.Common.ps1')
$reportPath = Join-Path $root '.local-private/shell-regression/latest.json'
$report = Get-Content -LiteralPath $reportPath -Raw -Encoding UTF8 | ConvertFrom-Json
if (-not $ApplicationExecutable) { $ApplicationExecutable = $report.applicationExecutable }
$ApplicationExecutable = (Get-Item -LiteralPath $ApplicationExecutable).FullName
Assert-ShellRegressionEvidence -Root $root -Report $reportPath -Executable $ApplicationExecutable
if ([Security.Principal.WindowsPrincipal]::new([Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Run as the normal desktop user, not as administrator.'
}
$sessionId = (Get-Process -Id $PID).SessionId
$processFilter = "Name='NativeTabBar.exe' AND SessionId=$sessionId"
$running = @(Get-CimInstance Win32_Process -Filter $processFilter | Where-Object { $_.CommandLine -notmatch '--native-(shell-operation|query-location)' })
if ($running.Count -and -not $SuspendRunningApplication) {
    throw 'Exit NativeTabBar first, or specify -SuspendRunningApplication. No process was stopped.'
}
$keys = @('NATIVE_TABBAR_DIAGNOSTICS', 'NATIVE_TABBAR_DIAGNOSTIC_PATHS', 'NATIVE_TABBAR_DIAGNOSTIC_DIRECTORY')
$previous = @{}
foreach ($key in $keys) { $previous[$key] = [Environment]::GetEnvironmentVariable($key, 'Process') }
$resume = New-Object System.Collections.Generic.List[string]
$application = $null
$started = $false
try {
    foreach ($path in @($running.ExecutablePath | Sort-Object -Unique)) {
        if (-not $path) { throw 'Cannot identify running executable.' }
        $close = Start-Process -FilePath $path -ArgumentList '--native-setup-close' -WindowStyle Hidden -PassThru
        try {
            # Retain the process handle so Windows PowerShell 5.1 preserves ExitCode.
            $null = $close.Handle
            if (-not $close.WaitForExit(20000)) { throw 'Graceful close timed out. No forced termination was attempted.' }
            if ($close.ExitCode -ne 0) { throw "Graceful close failed: $($close.ExitCode)" }
            $resume.Add($path)
        } finally { $close.Dispose() }
    }
    $deadline = [DateTime]::UtcNow.AddSeconds(20)
    while (@(Get-CimInstance Win32_Process -Filter $processFilter).Count) {
        if ([DateTime]::UtcNow -ge $deadline) { throw 'NativeTabBar did not exit. No forced termination was attempted.' }
        Start-Sleep -Milliseconds 100
    }
    $session = Join-Path $root ('.local-private/diagnostics/' + [DateTime]::UtcNow.ToString('yyyyMMddTHHmmssZ') + '-' + [guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Path $session | Out-Null
    $env:NATIVE_TABBAR_DIAGNOSTICS = '1'
    $env:NATIVE_TABBAR_DIAGNOSTIC_PATHS = $null
    $env:NATIVE_TABBAR_DIAGNOSTIC_DIRECTORY = $session
    $application = Start-Process -FilePath $ApplicationExecutable -ArgumentList '--background' -WindowStyle Hidden -PassThru
    $record = [ordered]@{startedUtc=[DateTime]::UtcNow.ToString('o'); processId=$application.Id;
        executable=$ApplicationExecutable; applicationSha256=(Get-FileHash -LiteralPath $ApplicationExecutable).Hash;
        sourceFingerprint=$report.sourceFingerprint; previousExecutables=@($running.ExecutablePath | Sort-Object -Unique);
        pathsEnabled=$false; logLimitBytes=1048576; archivedGenerations=3}
    [IO.File]::WriteAllText((Join-Path $session 'session.json'), ($record | ConvertTo-Json -Depth 4), [Text.UTF8Encoding]::new($false))
    $deadline = [DateTime]::UtcNow.AddSeconds(10)
    do {
        if ($application.HasExited) { throw "Diagnostic application exited: $($application.ExitCode). Evidence: $session" }
        $log = Join-Path $session 'NativeTabBar.cp-tabs.log'
        if ((Test-Path -LiteralPath $log) -and (Select-String -LiteralPath $log -SimpleMatch 'DiagnosticSession ready' -Quiet)) { break }
        Start-Sleep -Milliseconds 100
    } while ([DateTime]::UtcNow -lt $deadline)
    if (-not (Test-Path -LiteralPath $log) -or -not (Select-String -LiteralPath $log -SimpleMatch 'DiagnosticSession ready' -Quiet)) {
        throw "Diagnostic startup was not confirmed: $session"
    }
    Write-Host "Diagnostic application PID: $($application.Id)"
    Write-Host "Evidence: $session"
    Write-Host 'Paths are redacted. Each log rotates at 1 MiB; three archived generations (.1 to .3) are retained.'
    $started = $true
} finally {
    foreach ($key in $keys) { [Environment]::SetEnvironmentVariable($key, $previous[$key], 'Process') }
    try {
        # A delayed startup log is not permission to launch a second application.
        # Close helpers only request exit, so recheck live processes before recovery.
        if (-not $started -and $resume.Count -and ($null -eq $application -or $application.HasExited)) {
            foreach ($path in $resume) {
                try {
                    $active = @(Get-CimInstance Win32_Process -Filter $processFilter | Where-Object { $_.CommandLine -notmatch '--native-(shell-operation|query-location)' })
                    if ($active.Count) { break }
                    Start-Process -FilePath $path -ArgumentList '--background' -WindowStyle Hidden | Out-Null
                } catch {
                    Write-Warning "Could not restore NativeTabBar from '$path': $($_.Exception.Message)"
                }
            }
        }
    } catch {
        Write-Warning "Could not confirm diagnostic process exit; no recovery launch attempted: $($_.Exception.Message)"
    } finally {
        if ($null -ne $application) { $application.Dispose() }
    }
}
