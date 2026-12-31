[CmdletBinding()]
param([string]$ScriptPath)
$ErrorActionPreference = 'Stop'
if (-not $ScriptPath) { $ScriptPath = Join-Path $PSScriptRoot '../tools/Start-Diagnostics.ps1' }
$source = [IO.File]::ReadAllText($ScriptPath)
# Execute the production lifecycle unchanged; prerequisite evidence/admin checks
# precede this boundary. All process APIs below are fakes, never desktop actions.
$start = $source.IndexOf('$sessionId = (Get-Process -Id $PID).SessionId')
if ($start -lt 0) { throw 'Diagnostic lifecycle boundary was not found.' }
$body = [scriptblock]::Create($source.Substring($start))
$fixture = Join-Path $PSScriptRoot ('../artifacts/diagnostic-start-tests/' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $fixture -Force | Out-Null
# Exercise the actual report reader before the mocked process lifecycle.
$reportPath = Join-Path $fixture 'unicode.json'
$expectedPath = Join-Path $fixture ("$([char]0x65e5)$([char]0x672c)\NativeTabBar.exe")
[IO.File]::WriteAllText($reportPath, (@{applicationExecutable=$expectedPath} | ConvertTo-Json), [Text.UTF8Encoding]::new($false))
$reader = $source.IndexOf('$report = Get-Content')
$afterReader = $source.IndexOf('if (-not $ApplicationExecutable)')
. ([scriptblock]::Create($source.Substring($reader, $afterReader - $reader)))
if ($report.applicationExecutable -cne $expectedPath) { throw 'Diagnostic executable path was corrupted' }
Write-Output 'PASS UTF-8 diagnostic report'
$keys = @('NATIVE_TABBAR_DIAGNOSTICS','NATIVE_TABBAR_DIAGNOSTIC_PATHS','NATIVE_TABBAR_DIAGNOSTIC_DIRECTORY')
$original = @{}
foreach ($key in $keys) { $original[$key] = [Environment]::GetEnvironmentVariable($key, 'Process') }
function Invoke-Scenario([string]$Name, [int]$ExpectedRestarts, [bool]$ExpectedFailure) {
    $root = Join-Path $fixture $Name
    Microsoft.PowerShell.Management\New-Item -ItemType Directory -Path $root -Force | Out-Null
    $ApplicationExecutable = Join-Path $root 'diagnostic.exe'
    $oldExecutable = Join-Path $root 'original.exe'
    [IO.File]::WriteAllText($ApplicationExecutable, 'fixture, never executed')
    $report = @{sourceFingerprint='test-fixture'}
    $SuspendRunningApplication = $true
    $observed = @{queries=0; restarts=0; closeDisposed=0; diagnosticDisposed=0; warnings=[Collections.Generic.List[string]]::new()}
    foreach ($key in $keys) { [Environment]::SetEnvironmentVariable($key, 'before-' + $key, 'Process') }
    function Get-CimInstance {
        param($ClassName,$Filter)
        $observed.queries++
        $currentSession = (Get-Process -Id $PID).SessionId
        if ($Filter -notmatch "\bSessionId\s*=\s*$currentSession\b") {
            $observed.unscoped = $true
            return [pscustomobject]@{ExecutablePath='X:\OtherSession\NativeTabBar.exe'; CommandLine='NativeTabBar.exe --background'}
        }
        if ($observed.queries -eq 1 -and $Name -ne 'no-original') {
            return [pscustomobject]@{ExecutablePath=$oldExecutable; CommandLine='original.exe --background'}
        }
        if ($observed.queries -ge 3 -and $Name -eq 'query-failure') { throw 'Injected process query failure' }
        if ($observed.queries -ge 3 -and $Name -eq 'concurrent-start') {
            return [pscustomobject]@{ExecutablePath='another.exe'; CommandLine='another.exe --background'}
        }
    }
    function New-Item {
        param($ItemType,$Path)
        if ($Name -eq 'directory-failure') { throw 'Injected directory failure' }
        Microsoft.PowerShell.Management\New-Item -ItemType $ItemType -Path $Path
    }
    function Start-Process {
        param($FilePath,$ArgumentList,$WindowStyle,[switch]$PassThru)
        if ($WindowStyle -ne 'Hidden') { throw 'Visible process requested' }
        if ($ArgumentList -eq '--native-setup-close') {
            $process = [pscustomobject]@{ExitCode=0}
            $process | Add-Member ScriptMethod WaitForExit { param($milliseconds) return $true }
            $process | Add-Member ScriptMethod Dispose { $observed.closeDisposed++ }
            return $process
        }
        if ($FilePath -eq $oldExecutable) {
            $observed.restarts++
            foreach ($key in $keys) {
                if ([Environment]::GetEnvironmentVariable($key,'Process') -ne ('before-' + $key)) { throw 'Recovery inherited diagnostic environment' }
            }
            if ($Name -eq 'recovery-failure') { throw 'Injected recovery failure' }
            return
        }
        if ($Name -notin @('success','early-exit','init-failure','alive-timeout')) { throw 'Injected launch failure' }
        $process = [pscustomobject]@{Id=123; HasExited=($Name -eq 'early-exit'); ExitCode=7}
        $process | Add-Member ScriptMethod Dispose { $observed.diagnosticDisposed++ }
        if ($Name -in @('success','init-failure')) {
            $marker = if ($Name -eq 'success') { 'DiagnosticSession started','DiagnosticSession ready' -join [Environment]::NewLine } else { 'DiagnosticSession started' }
            [IO.File]::WriteAllText((Join-Path $env:NATIVE_TABBAR_DIAGNOSTIC_DIRECTORY 'NativeTabBar.cp-tabs.log'), $marker)
        }
        $observed.diagnosticProcess = $process
        return $process
    }
    function Start-Sleep {
        param($Milliseconds)
        if ($Name -eq 'init-failure') { $observed.diagnosticProcess.HasExited = $true }
        else { Microsoft.PowerShell.Utility\Start-Sleep -Milliseconds $Milliseconds }
    }
    function Write-Warning { param($Message) $observed.warnings.Add([string]$Message) }
    $failure = $null
    try { & $body } catch { $failure = $_.Exception.Message }
    if ($Name -eq 'success' -and @(Get-ChildItem -LiteralPath (Join-Path $root '.local-private/diagnostics') -Recurse -Filter session.json).Count -ne 1) {
        throw 'Diagnostic session not saved in private storage.'
    }
    if ($observed.unscoped) { throw "$Name queried other Windows sessions" }
    if (($null -ne $failure) -ne $ExpectedFailure) { throw "$Name unexpected error: $failure" }
    if ($observed.restarts -ne $ExpectedRestarts) { throw "$Name recovery count $($observed.restarts), expected $ExpectedRestarts; error: $failure" }
    if ($Name -ne 'no-original' -and $observed.closeDisposed -ne 1) { throw "$Name close handle not disposed" }
    if ($Name -in @('success','early-exit','init-failure','alive-timeout') -and $observed.diagnosticDisposed -ne 1) { throw "$Name diagnostic handle not disposed" }
    foreach ($key in $keys) {
        if ([Environment]::GetEnvironmentVariable($key,'Process') -ne ('before-' + $key)) { throw "$Name environment not restored" }
    }
    if ($Name -in @('recovery-failure','query-failure') -and $observed.warnings.Count -eq 0) { throw "$Name recovery failure was hidden" }
    if ($Name -eq 'recovery-failure' -and $failure -ne 'Injected launch failure') { throw 'Original launch failure was masked' }
    Write-Output "PASS $Name"
}
try {
    Invoke-Scenario 'launch-failure' 1 $true
    Invoke-Scenario 'directory-failure' 1 $true
    Invoke-Scenario 'early-exit' 1 $true
    Invoke-Scenario 'init-failure' 1 $true
    Invoke-Scenario 'recovery-failure' 1 $true
    Invoke-Scenario 'concurrent-start' 0 $true
    Invoke-Scenario 'query-failure' 0 $true
    Invoke-Scenario 'no-original' 0 $true
    Invoke-Scenario 'success' 0 $false
    Invoke-Scenario 'alive-timeout' 0 $true
} finally {
    foreach ($key in $keys) { [Environment]::SetEnvironmentVariable($key, $original[$key], 'Process') }
}