param(
    [Parameter(Mandatory = $true)]
    [string[]]$MsiPath,
    [switch]$RefreshProductCode
)

$ErrorActionPreference = 'Stop'

$actionName = 'NativeTabBarCloseRunningProcess'
$binaryName = 'NativeTabBarCloseRunningProcessBinary'
$previousActionBinaryName = 'NativeTabBarCloseRunningProcessScript'
$actionType = 2
$actionTarget = '"[TARGETDIR]NativeTabBar.exe" "[UserSID]"'
$managedInstallActionName = '_E2E8DF0E_1F4F_45B4_A665_76E7300B4B0F.install'
$commitCustomActionFlag = 0x0200
$closeExecutables = @{}

function ConvertTo-MsiSqlLiteral {
    param(
        [string]$Value
    )

    if ($null -eq $Value) {
        return ''
    }

    return $Value.Replace("'", "''")
}

function Invoke-MsiSql {
    param(
        [object]$Database,
        [string]$Sql
    )

    $view = $Database.GetType().InvokeMember(
        'OpenView',
        'InvokeMethod',
        $null,
        $Database,
        @($Sql))
    try {
        $view.GetType().InvokeMember('Execute', 'InvokeMethod', $null, $view, $null) | Out-Null
    }
    finally {
        if ($null -ne $view) {
            $view.GetType().InvokeMember('Close', 'InvokeMethod', $null, $view, $null) | Out-Null
            [System.Runtime.InteropServices.Marshal]::ReleaseComObject($view) | Out-Null
        }
    }
}

function Get-MsiScalar {
    param(
        [object]$Database,
        [string]$Sql
    )

    $view = $Database.GetType().InvokeMember(
        'OpenView',
        'InvokeMethod',
        $null,
        $Database,
        @($Sql))
    try {
        $view.GetType().InvokeMember('Execute', 'InvokeMethod', $null, $view, $null) | Out-Null
        $record = $view.GetType().InvokeMember('Fetch', 'InvokeMethod', $null, $view, $null)
        if ($null -eq $record) {
            return $null
        }

        try {
            return $record.GetType().InvokeMember('StringData', 'GetProperty', $null, $record, @(1))
        }
        finally {
            [System.Runtime.InteropServices.Marshal]::ReleaseComObject($record) | Out-Null
        }
    }
    finally {
        if ($null -ne $view) {
            $view.GetType().InvokeMember('Close', 'InvokeMethod', $null, $view, $null) | Out-Null
            [System.Runtime.InteropServices.Marshal]::ReleaseComObject($view) | Out-Null
        }
    }
}

function Set-MsiBinaryStream {
    param(
        [object]$Installer,
        [object]$Database,
        [string]$Name,
        [string]$FilePath
    )

    $escapedName = ConvertTo-MsiSqlLiteral $Name
    $view = $null
    $record = $null
    try {
        Invoke-MsiSql $Database "DELETE FROM ``Binary`` WHERE ``Name``='$escapedName'"
        $view = $Database.GetType().InvokeMember(
            'OpenView',
            'InvokeMethod',
            $null,
            $Database,
            @("INSERT INTO ``Binary`` (``Name``, ``Data``) VALUES ('$escapedName', ?)"))
        $record = $Installer.GetType().InvokeMember('CreateRecord', 'InvokeMethod', $null, $Installer, @(1))
        $record.GetType().InvokeMember('SetStream', 'InvokeMethod', $null, $record, @(1, $FilePath)) | Out-Null
        $view.GetType().InvokeMember('Execute', 'InvokeMethod', $null, $view, @($record)) | Out-Null
    }
    finally {
        if ($null -ne $record) {
            [System.Runtime.InteropServices.Marshal]::ReleaseComObject($record) | Out-Null
        }

        if ($null -ne $view) {
            $view.GetType().InvokeMember('Close', 'InvokeMethod', $null, $view, $null) | Out-Null
            [System.Runtime.InteropServices.Marshal]::ReleaseComObject($view) | Out-Null
        }
    }
}

function Set-ProductIconStream {
    param([object]$Installer, [object]$Database)

    # VS Installer Projects corrupts PNG-backed ICO directory entries when
    # extracting the EXE icon. Preserve the original ICO stream byte-for-byte.
    $name = Get-MsiScalar $Database "SELECT ``Value`` FROM ``Property`` WHERE ``Property``='ARPPRODUCTICON'"
    if ([string]::IsNullOrEmpty($name)) { throw 'ARPPRODUCTICON is missing.' }
    $escapedName = ConvertTo-MsiSqlLiteral $name
    $iconPath = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..\NativeTabBar\NativeTabBar.ico')).Path
    $view = $null
    $record = $null
    try {
        $view = $Database.OpenView("UPDATE ``Icon`` SET ``Data``=? WHERE ``Name``='$escapedName'")
        $record = $Installer.CreateRecord(1)
        $record.SetStream(1, $iconPath)
        $view.Execute($record)
    }
    finally {
        if ($null -ne $record) { [void][Runtime.InteropServices.Marshal]::ReleaseComObject($record) }
        if ($null -ne $view) {
            $view.Close()
            [void][Runtime.InteropServices.Marshal]::ReleaseComObject($view)
        }
    }
}

function Add-PreValidateSequenceAction {
    param(
        [object]$Database,
        [string]$TableName,
        [string]$ActionName,
        [bool]$Required
    )

    $escapedActionName = ConvertTo-MsiSqlLiteral $ActionName
    Invoke-MsiSql $Database "DELETE FROM ``$TableName`` WHERE ``Action``='$escapedActionName'"

    $installValidateSequence = Get-MsiScalar $Database "SELECT ``Sequence`` FROM ``$TableName`` WHERE ``Action``='InstallValidate'"
    if ([string]::IsNullOrEmpty($installValidateSequence)) {
        if ($Required) {
            throw "$TableName does not contain InstallValidate. Cannot add $ActionName."
        }

        Write-Host "$TableName does not contain InstallValidate. Skipping $ActionName."
        return
    }

    [int]$sequence = [int]$installValidateSequence - 1
    if ($sequence -lt 1) {
        $sequence = 1
    }

    Invoke-MsiSql $Database "INSERT INTO ``$TableName`` (``Action``, ``Condition``, ``Sequence``) VALUES ('$escapedActionName', '', $sequence)"
}

function Confirm-PreValidateSequenceAction {
    param(
        [object]$Database,
        [string]$ActionName
    )

    $escapedActionName = ConvertTo-MsiSqlLiteral $ActionName
    $actionSequence = Get-MsiScalar $Database "SELECT ``Sequence`` FROM ``InstallExecuteSequence`` WHERE ``Action``='$escapedActionName'"
    $installValidateSequence = Get-MsiScalar $Database "SELECT ``Sequence`` FROM ``InstallExecuteSequence`` WHERE ``Action``='InstallValidate'"

    if ([string]::IsNullOrEmpty($actionSequence) -or [string]::IsNullOrEmpty($installValidateSequence)) {
        throw "$ActionName was not added to InstallExecuteSequence."
    }

    if ([int]$actionSequence -ge [int]$installValidateSequence) {
        throw "$ActionName must run before InstallValidate. Current sequence: $actionSequence, InstallValidate: $installValidateSequence."
    }

    Write-Host "$ActionName scheduled before InstallValidate: $actionSequence < $installValidateSequence"
}

function Set-ManagedInstallCommitPolicy {
    param(
        [object]$Database,
        [string]$ManagedInstallActionName,
        [int]$CommitFlag
    )

    $escapedManagedInstallAction = ConvertTo-MsiSqlLiteral $ManagedInstallActionName
    $currentType = Get-MsiScalar $Database "SELECT ``Type`` FROM ``CustomAction`` WHERE ``Action``='$escapedManagedInstallAction'"
    if ([string]::IsNullOrEmpty($currentType)) {
        throw "$ManagedInstallActionName does not have a CustomAction type."
    }

    [int]$commitType = [int]$currentType -bor $CommitFlag
    Invoke-MsiSql $Database "UPDATE ``CustomAction`` SET ``Type``=$commitType WHERE ``Action``='$escapedManagedInstallAction'"

    $actualType = Get-MsiScalar $Database "SELECT ``Type`` FROM ``CustomAction`` WHERE ``Action``='$escapedManagedInstallAction'"
    if (([int]$actualType -band $CommitFlag) -ne $CommitFlag) {
        throw "$ManagedInstallActionName was not configured as a commit custom action."
    }

    Write-Host "$ManagedInstallActionName runs only after the installation transaction commits."
}

function Confirm-CloseProcessCustomAction {
    param(
        [object]$Database,
        [string]$ActionName,
        [int]$ExpectedType,
        [string]$ExpectedBinaryName,
        [string]$ExpectedTarget
    )

    $escapedActionName = ConvertTo-MsiSqlLiteral $ActionName
    $escapedBinaryName = ConvertTo-MsiSqlLiteral $ExpectedBinaryName
    $actualType = Get-MsiScalar $Database "SELECT ``Type`` FROM ``CustomAction`` WHERE ``Action``='$escapedActionName'"
    $actualSource = Get-MsiScalar $Database "SELECT ``Source`` FROM ``CustomAction`` WHERE ``Action``='$escapedActionName'"
    $actualTarget = Get-MsiScalar $Database "SELECT ``Target`` FROM ``CustomAction`` WHERE ``Action``='$escapedActionName'"
    $binaryName = Get-MsiScalar $Database "SELECT ``Name`` FROM ``Binary`` WHERE ``Name``='$escapedBinaryName'"

    if ([string]::IsNullOrEmpty($binaryName)) {
        throw "$ExpectedBinaryName was not added to the Binary table."
    }

    if ([int]$actualType -ne $ExpectedType -or $actualSource -ne $ExpectedBinaryName -or $actualTarget -ne $ExpectedTarget) {
        throw "$ActionName CustomAction row is not the expected synchronous native EXE action."
    }
}

function Set-RegularShortcutPolicy {
    param(
        [object]$Database
    )

    $propertyValue = Get-MsiScalar $Database "SELECT ``Value`` FROM ``Property`` WHERE ``Property``='DISABLEADVTSHORTCUTS'"
    if ([string]::IsNullOrEmpty($propertyValue)) {
        Invoke-MsiSql $Database "INSERT INTO ``Property`` (``Property``, ``Value``) VALUES ('DISABLEADVTSHORTCUTS', '1')"
    }
    else {
        Invoke-MsiSql $Database "UPDATE ``Property`` SET ``Value``='1' WHERE ``Property``='DISABLEADVTSHORTCUTS'"
    }

    Invoke-MsiSql $Database "UPDATE ``Shortcut`` SET ``Icon_``=NULL, ``IconIndex``=NULL"
}

function Confirm-RegularShortcutPolicy {
    param(
        [object]$Database
    )

    $propertyValue = Get-MsiScalar $Database "SELECT ``Value`` FROM ``Property`` WHERE ``Property``='DISABLEADVTSHORTCUTS'"
    $shortcutIcon = Get-MsiScalar $Database "SELECT ``Icon_`` FROM ``Shortcut`` WHERE ``Icon_`` IS NOT NULL"
    $shortcutIconIndex = Get-MsiScalar $Database "SELECT ``IconIndex`` FROM ``Shortcut`` WHERE ``IconIndex`` IS NOT NULL"

    if ($propertyValue -ne '1') {
        throw 'DISABLEADVTSHORTCUTS was not set to 1.'
    }

    if (-not [string]::IsNullOrEmpty($shortcutIcon) -or -not [string]::IsNullOrEmpty($shortcutIconIndex)) {
        throw 'Shortcut icon overrides were not removed.'
    }
}

function Set-VersionIndependentUpgradePolicy {
    param(
        [object]$Database
    )

    $upgradeCode = Get-MsiScalar $Database "SELECT ``Value`` FROM ``Property`` WHERE ``Property``='UpgradeCode'"
    if ([string]::IsNullOrEmpty($upgradeCode)) {
        throw 'UpgradeCode is missing from the Property table.'
    }

    # Windows Installer can retain the same-version EXE despite early removal.
    # Include equal versions in file replacement, preserving newer files and
    # the usual registry and shortcut flags. Do not force feature selection.
    Invoke-MsiSql $Database 'DELETE FROM `Property` WHERE `Property`=''REINSTALLMODE'''
    Invoke-MsiSql $Database 'INSERT INTO `Property` (`Property`, `Value`) VALUES (''REINSTALLMODE'', ''emus'')'

    # Keep removal inside the rollback transaction before ProcessComponents.
    $initialize = Get-MsiScalar $Database 'SELECT `Sequence` FROM `InstallExecuteSequence` WHERE `Action`=''InstallInitialize'''
    $components = Get-MsiScalar $Database 'SELECT `Sequence` FROM `InstallExecuteSequence` WHERE `Action`=''ProcessComponents'''
    $remove = Get-MsiScalar $Database 'SELECT `Sequence` FROM `InstallExecuteSequence` WHERE `Action`=''RemoveExistingProducts'''
    if ([string]::IsNullOrEmpty($initialize) -or [string]::IsNullOrEmpty($components) -or
        [string]::IsNullOrEmpty($remove) -or [int]$initialize + 1 -ge [int]$components) {
        throw 'Cannot schedule transactional removal before installing replacement files.'
    }
    $sequence = [int]$initialize + 1
    Invoke-MsiSql $Database "UPDATE ``InstallExecuteSequence`` SET ``Sequence``=$sequence WHERE ``Action``='RemoveExistingProducts'"

    $escapedUpgradeCode = ConvertTo-MsiSqlLiteral $upgradeCode
    Invoke-MsiSql $Database "DELETE FROM ``Upgrade`` WHERE ``UpgradeCode``='$escapedUpgradeCode'"
    Invoke-MsiSql $Database "INSERT INTO ``Upgrade`` (``UpgradeCode``, ``VersionMin``, ``VersionMax``, ``Language``, ``Attributes``, ``Remove``, ``ActionProperty``) VALUES ('$escapedUpgradeCode', '0.0.0', NULL, NULL, 256, NULL, 'PREVIOUSVERSIONSINSTALLED')"
}

function Confirm-VersionIndependentUpgradePolicy {
    param(
        [object]$Database
    )

    $upgradeCode = Get-MsiScalar $Database "SELECT ``Value`` FROM ``Property`` WHERE ``Property``='UpgradeCode'"
    $escapedUpgradeCode = ConvertTo-MsiSqlLiteral $upgradeCode
    $versionMin = Get-MsiScalar $Database "SELECT ``VersionMin`` FROM ``Upgrade`` WHERE ``UpgradeCode``='$escapedUpgradeCode' AND ``ActionProperty``='PREVIOUSVERSIONSINSTALLED'"
    $versionMax = Get-MsiScalar $Database "SELECT ``VersionMax`` FROM ``Upgrade`` WHERE ``UpgradeCode``='$escapedUpgradeCode' AND ``ActionProperty``='PREVIOUSVERSIONSINSTALLED'"
    $attributes = Get-MsiScalar $Database "SELECT ``Attributes`` FROM ``Upgrade`` WHERE ``UpgradeCode``='$escapedUpgradeCode' AND ``ActionProperty``='PREVIOUSVERSIONSINSTALLED'"
    $newerProductAction = Get-MsiScalar $Database "SELECT ``ActionProperty`` FROM ``Upgrade`` WHERE ``UpgradeCode``='$escapedUpgradeCode' AND ``ActionProperty``='NEWERPRODUCTFOUND'"

    if ($versionMin -ne '0.0.0' -or -not [string]::IsNullOrEmpty($versionMax) -or [int]$attributes -ne 256) {
        throw 'The version-independent Upgrade row was not configured as expected.'
    }

    if (-not [string]::IsNullOrEmpty($newerProductAction)) {
        throw 'The newer-product blocking Upgrade row was not removed.'
    }

    Write-Host 'Upgrade policy replaces any installed NativeTabBar version without requiring a manual uninstall.'
}

function Set-RemovalHeading($Database, $Language) {
    # Clone the install heading so the two labels share the original geometry and style.
    Invoke-MsiSql $Database "DELETE FROM ``ControlCondition`` WHERE ``Dialog_``='FinishedForm' AND (``Control_``='BannerText' OR ``Control_``='BannerTextRemove')"
    Invoke-MsiSql $Database "DELETE FROM ``Control`` WHERE ``Dialog_``='FinishedForm' AND ``Control``='BannerTextRemove'"
    $view = $Database.OpenView("SELECT * FROM ``Control`` WHERE ``Dialog_``='FinishedForm' AND ``Control``='BannerText'")
    try {
        $view.Execute()
        $row = $view.Fetch()
        if ($null -eq $row) { throw 'Completion heading is missing.' }
        try {
            $font = [regex]::Match($row.StringData(10), '^\{[^}]+\}').Value
            $caption = if ($Language -eq '1041') { [regex]::Unescape('\u524a\u9664\u304c\u5b8c\u4e86\u3057\u307e\u3057\u305f\u3002') } else { 'Removal Complete' }
            $row.StringData(2) = 'BannerTextRemove'
            $row.StringData(10) = $font + $caption
            $row.StringData(11) = 'BannerBmp'
            $view.Modify(1, $row) # msiViewModifyInsert
        } finally { [void][Runtime.InteropServices.Marshal]::ReleaseComObject($row) }
    } finally { $view.Close(); [void][Runtime.InteropServices.Marshal]::ReleaseComObject($view) }
    Invoke-MsiSql $Database "UPDATE ``Control`` SET ``Control_Next``='BannerTextRemove' WHERE ``Dialog_``='FinishedForm' AND ``Control``='BannerText'"

    # Follow the existing BodyText / BodyTextRemove conditions, including repair.
    foreach ($suffix in '', 'Remove') {
        foreach ($action in 'Show', 'Hide') {
            $condition = Get-MsiScalar $Database "SELECT ``Condition`` FROM ``ControlCondition`` WHERE ``Dialog_``='FinishedForm' AND ``Control_``='BodyText$suffix' AND ``Action``='$action'"
            if (!$condition) { throw "Missing BodyText$suffix $action condition." }
            $condition = ConvertTo-MsiSqlLiteral $condition
            Invoke-MsiSql $Database "INSERT INTO ``ControlCondition`` (``Dialog_``, ``Control_``, ``Action``, ``Condition``) VALUES ('FinishedForm', 'BannerText$suffix', '$action', '$condition')"
        }
    }
}

foreach ($path in $MsiPath) {
    $resolvedPath = (Resolve-Path $path).Path
    Write-Host "Patching MSI pre-close action: $resolvedPath"

    $installer = New-Object -ComObject WindowsInstaller.Installer
    $database = $installer.GetType().InvokeMember(
        'OpenDatabase',
        'InvokeMethod',
        $null,
        $installer,
        @($resolvedPath, 1))

    try {
        $summary = $database.SummaryInformation(0)
        try { $template = $summary.Property(7).Split(';')[0] }
        finally { [void][Runtime.InteropServices.Marshal]::ReleaseComObject($summary) }
        $platform = switch ($template) {
            'Intel' { 'x86' }
            'x64' { 'x64' }
            default { throw "Unsupported MSI platform: $template" }
        }
        if (!$closeExecutables.ContainsKey($platform)) {
            $closeExecutables[$platform] = & (Join-Path $PSScriptRoot 'Build-InstallerClose.ps1') -Platform $platform
        }
        $closeExecutable = $closeExecutables[$platform]
        $escapedActionName = ConvertTo-MsiSqlLiteral $actionName
        $escapedPreviousActionBinaryName = ConvertTo-MsiSqlLiteral $previousActionBinaryName
        $escapedBinaryName = ConvertTo-MsiSqlLiteral $binaryName
        $escapedActionTarget = ConvertTo-MsiSqlLiteral $actionTarget

        Invoke-MsiSql $database "DELETE FROM ``CustomAction`` WHERE ``Action``='$escapedActionName'"
        Invoke-MsiSql $database "DELETE FROM ``Binary`` WHERE ``Name``='$escapedPreviousActionBinaryName'"
        Set-MsiBinaryStream $installer $database $binaryName $closeExecutable
        Invoke-MsiSql $database "INSERT INTO ``CustomAction`` (``Action``, ``Type``, ``Source``, ``Target``) VALUES ('$escapedActionName', $actionType, '$escapedBinaryName', '$escapedActionTarget')"

        Add-PreValidateSequenceAction $database 'InstallUISequence' $actionName $false
        Add-PreValidateSequenceAction $database 'InstallExecuteSequence' $actionName $true
        Confirm-CloseProcessCustomAction $database $actionName $actionType $binaryName $actionTarget
        Confirm-PreValidateSequenceAction $database $actionName
        $escapedManagedInstallAction = ConvertTo-MsiSqlLiteral $managedInstallActionName
        $managedInstallType = Get-MsiScalar $database "SELECT ``Type`` FROM ``CustomAction`` WHERE ``Action``='$escapedManagedInstallAction'"
        if ([string]::IsNullOrEmpty($managedInstallType)) {
            Write-Host "Legacy managed custom action is absent; native setup action is used."
        }
        else {
            Set-ManagedInstallCommitPolicy $database $managedInstallActionName $commitCustomActionFlag
        }
        # Startup registration is optional by specification. Preserve other action flags.
        $registrationName = Get-MsiScalar $database 'SELECT `Action` FROM `CustomAction` WHERE `Target`=''--native-setup-install'' OR `Target`=''--native-setup-install [UserSID]'''
        if ([string]::IsNullOrEmpty($registrationName)) { throw 'Native startup registration action is missing.' }
        $registrationName = ConvertTo-MsiSqlLiteral $registrationName
        $registrationType = [int](Get-MsiScalar $database "SELECT ``Type`` FROM ``CustomAction`` WHERE ``Action``='$registrationName'")
        # Explicitly select the installing user hive; deferred EXE tokens are not a user identity.
        $registrationType = $registrationType -bor 2048 -bor 64
        $unregistrationName = Get-MsiScalar $database 'SELECT `Action` FROM `CustomAction` WHERE `Target`=''--native-setup-uninstall'' OR `Target`=''--native-setup-uninstall [UserSID]'''
        if ([string]::IsNullOrEmpty($unregistrationName)) { throw 'Native startup unregistration action is missing.' }
        $unregistrationType = [int](Get-MsiScalar $database "SELECT ``Type`` FROM ``CustomAction`` WHERE ``Action``='$unregistrationName'")
        $unregistrationType = $unregistrationType -bor 2048
        Invoke-MsiSql $database "UPDATE ``CustomAction`` SET ``Type``=$unregistrationType, ``Target``='--native-setup-uninstall [UserSID]' WHERE ``Action``='$unregistrationName'"
        Invoke-MsiSql $database "UPDATE ``CustomAction`` SET ``Type``=$registrationType, ``Target``='--native-setup-install [UserSID]' WHERE ``Action``='$registrationName'"
        Set-RegularShortcutPolicy $database
        Confirm-RegularShortcutPolicy $database
        Set-ProductIconStream $installer $database
        # Rebuilt full MSI packages must enter the existing major-upgrade path,
        # even when ProductVersion is unchanged. Repairing the same MSI keeps its ID.
        if ($RefreshProductCode) {
            $productCode = '{' + [guid]::NewGuid().ToString().ToUpperInvariant() + '}'
            Invoke-MsiSql $database "UPDATE ``Property`` SET ``Value``='$productCode' WHERE ``Property``='ProductCode'"
        }
        Set-VersionIndependentUpgradePolicy $database
        Confirm-VersionIndependentUpgradePolicy $database
        # Type 18 runs the installed executable; 64 ignores launch failure after
        # the install has committed. The helper exits after delegating to Explorer.
        $launchAction = 'NativeTabBarLaunchAfterInstall'
        $fileKey = Get-MsiScalar $database 'SELECT `File` FROM `File` WHERE `FileName`=''NativeTabBar.exe'''
        if ([string]::IsNullOrEmpty($fileKey)) {
            $fileKey = Get-MsiScalar $database 'SELECT `Source` FROM `CustomAction` WHERE `Target`=''--native-setup-install'' OR `Target`=''--native-setup-install [UserSID]'''
        }
        $finalize = Get-MsiScalar $database 'SELECT `Sequence` FROM `InstallExecuteSequence` WHERE `Action`=''InstallFinalize'''
        if ([string]::IsNullOrEmpty($fileKey) -or [string]::IsNullOrEmpty($finalize)) {
            throw 'Installed executable or InstallFinalize is missing.'
        }
        $escapedFileKey = ConvertTo-MsiSqlLiteral $fileKey
        $launchSequence = [int]$finalize + 1
        Invoke-MsiSql $database "DELETE FROM ``InstallExecuteSequence`` WHERE ``Action``='$launchAction'"
        Invoke-MsiSql $database "DELETE FROM ``CustomAction`` WHERE ``Action``='$launchAction'"
        Invoke-MsiSql $database "INSERT INTO ``CustomAction`` (``Action``, ``Type``, ``Source``, ``Target``) VALUES ('$launchAction', 82, '$escapedFileKey', '--native-setup-launch')"
        Invoke-MsiSql $database "INSERT INTO ``InstallExecuteSequence`` (``Action``, ``Condition``, ``Sequence``) VALUES ('$launchAction', 'UILevel < 5 AND (NOT Installed OR REINSTALL) AND NOT REMOVE~=""ALL""', $launchSequence)"

        $language = Get-MsiScalar $database 'SELECT `Value` FROM `Property` WHERE `Property`=''ProductLanguage'''
        Set-RemovalHeading $database $language
        $maintenanceText = Get-MsiScalar $database 'SELECT `Text` FROM `Control` WHERE `Dialog_`=''MaintenanceForm'' AND `Control`=''FinishButton'''
        if ([string]::IsNullOrEmpty($maintenanceText)) { throw 'Maintenance action button is missing.' }
        $font = [regex]::Match($maintenanceText, '^\{[^}]+\}').Value
        $caption = if ($language -eq '1041') { [string][char]0x5B9F + [char]0x884C + '(&E)' } else { '&Apply' }
        $maintenanceText = ConvertTo-MsiSqlLiteral ($font + $caption)
        Invoke-MsiSql $database "UPDATE ``Control`` SET ``Text``='$maintenanceText' WHERE ``Dialog_``='MaintenanceForm' AND ``Control``='FinishButton'"

        # Full UI must keep the success dialog visible until the user closes it.
        # Starting Explorer before FinishedForm can activate restored folder windows.
        $finish = Get-MsiScalar $database 'SELECT `Ordering` FROM `ControlEvent` WHERE `Dialog_`=''FinishedForm'' AND `Control_`=''CloseButton'' AND `Event`=''EndDialog'''
        if ([string]::IsNullOrEmpty($finish)) { throw 'Success dialog close event is missing.' }
        Invoke-MsiSql $database "DELETE FROM ``ControlEvent`` WHERE ``Dialog_``='FinishedForm' AND ``Control_``='CloseButton' AND ``Event``='DoAction' AND ``Argument``='$launchAction'"
        Invoke-MsiSql $database "UPDATE ``ControlEvent`` SET ``Ordering``=1 WHERE ``Dialog_``='FinishedForm' AND ``Control_``='CloseButton' AND ``Event``='EndDialog'"
        Invoke-MsiSql $database "INSERT INTO ``ControlEvent`` (``Dialog_``, ``Control_``, ``Event``, ``Argument``, ``Condition``, ``Ordering``) VALUES ('FinishedForm', 'CloseButton', 'DoAction', '$launchAction', '(NOT Installed OR REINSTALL) AND NOT REMOVE~=""ALL""', 0)"

        $database.GetType().InvokeMember('Commit', 'InvokeMethod', $null, $database, $null) | Out-Null
    }
    finally {
        [System.Runtime.InteropServices.Marshal]::ReleaseComObject($database) | Out-Null
        [System.Runtime.InteropServices.Marshal]::ReleaseComObject($installer) | Out-Null
    }
}
