[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$MsiPath,
    [string]$PatchScript
)
$ErrorActionPreference = 'Stop'
if ([string]::IsNullOrEmpty($PatchScript)) {
    $PatchScript = Join-Path $PSScriptRoot '..\tools\Patch-SetupMsiPreClose.ps1'
}
$source = (Resolve-Path -LiteralPath $MsiPath).Path
$originalHash = (Get-FileHash -LiteralPath $source).Hash
$directory = Join-Path $PSScriptRoot ('..\artifacts\installer-patch-tests\' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $directory -Force | Out-Null
$fixture = Join-Path $directory 'Fixture.msi'
Copy-Item -LiteralPath $source -Destination $fixture
$installer = New-Object -ComObject WindowsInstaller.Installer
$action = '_E2E8DF0E_1F4F_45B4_A665_76E7300B4B0F.install'
function Invoke-Sql($database, [string]$sql, [switch]$Read) {
    $view = $database.OpenView($sql)
    try {
        $view.Execute() | Out-Null
        if ($Read) {
            $row = $view.Fetch()
            if ($null -eq $row) { throw 'Missing fixture action.' }
            try { return $row.IntegerData(1) }
            finally { [Runtime.InteropServices.Marshal]::ReleaseComObject($row) | Out-Null }
        }
    } finally {
        $view.Close() | Out-Null
        [Runtime.InteropServices.Marshal]::ReleaseComObject($view) | Out-Null
    }
}
try {
    # Never execute this MSI: exercise the patcher against a private database copy.
    $db = $installer.OpenDatabase([IO.Path]::GetFullPath($fixture), 1)
    try {
        Invoke-Sql $db "DELETE FROM ``CustomAction`` WHERE ``Action``='$action'"
        Invoke-Sql $db "INSERT INTO ``CustomAction`` (``Action``, ``Type``, ``Source``, ``Target``) VALUES ('$action', 1025, 'FixtureOnly', 'FixtureOnly')"
        Invoke-Sql $db 'UPDATE `InstallExecuteSequence` SET `Sequence`=6550 WHERE `Action`=''RemoveExistingProducts'''
        $db.Commit()
    } finally { [Runtime.InteropServices.Marshal]::ReleaseComObject($db) | Out-Null }
    & $PatchScript -MsiPath @($fixture)
    $db = $installer.OpenDatabase([IO.Path]::GetFullPath($fixture), 0)
    try {
        $closeType = Invoke-Sql $db 'SELECT `Type` FROM `CustomAction` WHERE `Action`=''NativeTabBarCloseRunningProcess''' -Read
        if ($closeType -ne 2) { throw 'Repatch must install the synchronous native close action.' }
        $legacy = $db.OpenView('SELECT `Name` FROM `Binary` WHERE `Name`=''NativeTabBarCloseRunningProcessScript''')
        try {
            $legacy.Execute()
            if ($null -ne $legacy.Fetch()) { throw 'Repatch retained the legacy VBScript stream.' }
        } finally { $legacy.Close(); [void][Runtime.InteropServices.Marshal]::ReleaseComObject($legacy) }
        $actual = Invoke-Sql $db "SELECT ``Type`` FROM ``CustomAction`` WHERE ``Action``='$action'" -Read
        if ($actual -ne (1025 -bor 512)) { throw "Legacy action was not converted to commit: $actual" }
        $initialize = Invoke-Sql $db 'SELECT `Sequence` FROM `InstallExecuteSequence` WHERE `Action`=''InstallInitialize''' -Read
        $remove = Invoke-Sql $db 'SELECT `Sequence` FROM `InstallExecuteSequence` WHERE `Action`=''RemoveExistingProducts''' -Read
        $components = Invoke-Sql $db 'SELECT `Sequence` FROM `InstallExecuteSequence` WHERE `Action`=''ProcessComponents''' -Read
        if ($remove -ne $initialize + 1 -or $remove -ge $components) {
            throw 'Same-version upgrade must remove old files inside the transaction before new components are processed.'
        }
    } finally { [Runtime.InteropServices.Marshal]::ReleaseComObject($db) | Out-Null }
    function Get-Identity {
        $identityDb = $installer.OpenDatabase([IO.Path]::GetFullPath($fixture), 0)
        try {
            $values = @{}
            foreach ($name in @('ProductCode', 'ProductVersion', 'UpgradeCode', 'ProductLanguage')) {
                $view = $identityDb.OpenView("SELECT ``Value`` FROM ``Property`` WHERE ``Property``='$name'")
                try {
                    $view.Execute()
                    $row = $view.Fetch()
                    try { $values[$name] = $row.StringData(1) }
                    finally { [void][Runtime.InteropServices.Marshal]::ReleaseComObject($row) }
                } finally { $view.Close(); [void][Runtime.InteropServices.Marshal]::ReleaseComObject($view) }
            }
            return $values
        } finally { [void][Runtime.InteropServices.Marshal]::ReleaseComObject($identityDb) }
    }
    $before = Get-Identity
    & $PatchScript -MsiPath @($fixture) -RefreshProductCode
    $after = Get-Identity
    if ($before.ProductCode -eq $after.ProductCode -or [guid]$after.ProductCode -eq [guid]::Empty) {
        throw 'A rebuilt package must have a new valid ProductCode.'
    }
    foreach ($name in @('ProductVersion', 'UpgradeCode', 'ProductLanguage')) {
        if ($before[$name] -ne $after[$name]) { throw "Identity field changed unexpectedly: $name" }
    }
    & $PatchScript -MsiPath @($fixture)
    if ((Get-Identity).ProductCode -ne $after.ProductCode) { throw 'Ordinary patching changed ProductCode.' }
    & $PatchScript -MsiPath @($fixture) -RefreshProductCode
    if ((Get-Identity).ProductCode -eq $after.ProductCode) { throw 'Next build reused ProductCode.' }
    Write-Output 'PASS rebuilt package identity; version, upgrade family and language preserved; ordinary patch is stable.'
    if ((Get-FileHash -LiteralPath $source).Hash -ne $originalHash) { throw 'Source MSI was modified.' }
    Write-Output 'PASS legacy managed action commit flag; source MSI unchanged.'
} finally { [Runtime.InteropServices.Marshal]::ReleaseComObject($installer) | Out-Null }
