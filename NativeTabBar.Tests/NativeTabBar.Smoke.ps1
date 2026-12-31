[CmdletBinding()]
param(
    [string]$Executable
)

$ErrorActionPreference = 'Stop'
if ([string]::IsNullOrWhiteSpace($Executable)) {
    $Executable = Join-Path $PSScriptRoot '..\NativeTabBar\Release\NativeTabBar.exe'
}
$runKey = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
$valueName = 'NativeTabBar'

if (-not (Test-Path -LiteralPath $Executable)) {
    throw "Native executable was not found: $Executable"
}

$key = [Microsoft.Win32.Registry]::CurrentUser.OpenSubKey("Software\Microsoft\Windows\CurrentVersion\Run", $true)
if ($null -eq $key) { throw "Cannot open the startup registry key for restoration." }
$existed = $key.GetValueNames() -contains $valueName
$original = if ($existed) { $key.GetValue($valueName, $null, [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames) }
$kind = if ($existed) { $key.GetValueKind($valueName) }
$userSid = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
try {
    $install = Start-Process -FilePath $Executable -ArgumentList @('--native-setup-install', $userSid) -PassThru -Wait -WindowStyle Hidden
    if ($install.ExitCode -ne 0) { throw "Registration failed: $($install.ExitCode)" }
    $registered = (Get-ItemProperty -Path $runKey -Name $valueName -ErrorAction Stop).$valueName
    $expected = '"' + [IO.Path]::GetFullPath($Executable) + '" --background'
    if ($registered -ne $expected) { throw "Unexpected startup command: $registered" }
    $invalid = Start-Process -FilePath $Executable -ArgumentList @('--native-setup-install', 'invalid-sid') -PassThru -Wait -WindowStyle Hidden
    if ($invalid.ExitCode -eq 0 -or (Get-ItemProperty -Path $runKey -Name $valueName).$valueName -ne $expected) {
        throw 'Invalid target SID was accepted or changed the registration.'
    }
    $uninstall = Start-Process -FilePath $Executable -ArgumentList @('--native-setup-uninstall', $userSid) -PassThru -Wait -WindowStyle Hidden
    if ($uninstall.ExitCode -ne 0) { throw "Unregistration failed: $($uninstall.ExitCode)" }
    if (Get-ItemProperty -Path $runKey -Name $valueName -ErrorAction SilentlyContinue) {
        throw 'NativeTabBar startup value was not removed.'
    }
} finally {
    if ($existed) { $key.SetValue($valueName, $original, $kind) }
    else { $key.DeleteValue($valueName, $false) }
    $key.Close()
}
Write-Output 'NativeTabBar smoke test passed; original startup registration restored.'
