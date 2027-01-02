[CmdletBinding()]
param(
    [Parameter(Mandatory = $true, ValueFromRemainingArguments = $true)]
    [string[]]$MsiPath
)

$ErrorActionPreference = 'Stop'
$installer = New-Object -ComObject WindowsInstaller.Installer

function Get-TableRows([object]$Database, [string]$Query) {
    $view = $Database.OpenView($Query)
    try {
        $view.Execute()
        $rows = @()
        while ($true) {
            $row = $view.Fetch()
            if ($null -eq $row) { break }
            $rows += ,$row
        }
        return $rows
    }
    finally {
        $view.Close()
        [Runtime.InteropServices.Marshal]::ReleaseComObject($view) | Out-Null
    }
}

foreach ($path in $MsiPath) {
    $resolved = (Resolve-Path -LiteralPath $path).Path
    $database = $installer.GetType().InvokeMember('OpenDatabase', 'InvokeMethod', $null, $installer, @($resolved, 0))
    try {
        $expectedUpgradeCode = '{2B7E64D9-DC32-4CA9-9E15-5873B0666F43}'
        $properties = @{}
        foreach ($row in @(Get-TableRows $database 'SELECT `Property`, `Value` FROM `Property`' | Where-Object { $null -ne $_ })) {
            $properties[$row.StringData(1)] = $row.StringData(2)
        }
        if ($properties['ProductName'] -ne 'NativeTabBar' -or
            $properties['UpgradeCode'] -ne $expectedUpgradeCode) {
            throw "$resolved does not use the independent NativeTabBar product family"
        }
        if ($properties['REINSTALLMODE'] -ne 'emus') {
            throw "$resolved must replace equal-version files during architecture changes"
        }
        $productIcon = $properties['ARPPRODUCTICON']
        if ([string]::IsNullOrWhiteSpace($productIcon)) {
            throw "$resolved has no Add/Remove Programs icon"
        }
        $icons = @(Get-TableRows $database 'SELECT `Name`, `Data` FROM `Icon`' | Where-Object { $null -ne $_ })
        try {
            $matchingIcons = @($icons | Where-Object { $_.StringData(1) -eq $productIcon })
            if ($matchingIcons.Count -ne 1 -or $matchingIcons[0].DataSize(2) -le 0) {
                throw "$resolved has no embedded data for its Add/Remove Programs icon"
            }
        }
        finally {
            foreach ($icon in $icons) {
                [Runtime.InteropServices.Marshal]::ReleaseComObject($icon) | Out-Null
            }
        }
        $upgradeRows = @(Get-TableRows $database 'SELECT `UpgradeCode` FROM `Upgrade`' | Where-Object { $null -ne $_ })
        if ($upgradeRows.Count -eq 0) { throw "$resolved has no NativeTabBar upgrade policy" }
        foreach ($row in $upgradeRows) {
            if ($row.StringData(1) -ne $expectedUpgradeCode) {
                throw "$resolved targets another product family for upgrade"
            }
        }
        $files = @(Get-TableRows $database 'SELECT `FileName` FROM `File`' | Where-Object { $null -ne $_ } | ForEach-Object { $_.StringData(1) })
        if (-not ($files | Where-Object { $_ -match '(?i)(^|\|)NativeTabBar\.exe$' })) {
            throw "$resolved does not contain NativeTabBar.exe"
        }
        if (@($files | Where-Object { $_ -match '(?i)\.exe$' }).Count -ne 1) {
            throw "$resolved must contain exactly one executable: NativeTabBar.exe"
        }
        if ($files | Where-Object { $_ -match '(?i)(^|\|)KjTabBar\.exe$' }) {
            throw "$resolved still contains a legacy KjTabBar.exe payload"
        }
        $actions = @(Get-TableRows $database 'SELECT `Action`, `Target` FROM `CustomAction`')
        $targets = $actions | Where-Object { $null -ne $_ } | ForEach-Object { $_.StringData(2) }
        if (-not ($targets -contains '--native-setup-install [UserSID]')) {
            throw "$resolved is missing --native-setup-install"
        }
        if (-not ($targets -contains '--native-setup-uninstall [UserSID]')) {
            throw "$resolved is missing --native-setup-uninstall"
        }
        $registration = @(Get-TableRows $database 'SELECT `Type` FROM `CustomAction` WHERE `Target`=''--native-setup-install [UserSID]''' | Where-Object { $null -ne $_ })
        if ($registration.Count -ne 1 -or ($registration[0].IntegerData(1) -band 64) -eq 0) {
            throw "$resolved must tolerate optional startup registration failure"
        }
        foreach ($target in @('--native-setup-install [UserSID]', '--native-setup-uninstall [UserSID]')) {
            $userAction = @(Get-TableRows $database "SELECT ``Type`` FROM ``CustomAction`` WHERE ``Target``='$target'" | Where-Object { $null -ne $_ })
            if ($userAction.Count -ne 1 -or ($userAction[0].IntegerData(1) -band 2048) -eq 0) {
                throw "$resolved must target the installing user hive from the deferred action"
            }
        }
        $launch = @(Get-TableRows $database 'SELECT `Type`, `Source`, `Target` FROM `CustomAction` WHERE `Action`=''NativeTabBarLaunchAfterInstall''' | Where-Object { $null -ne $_ })
        $sequence = @(Get-TableRows $database 'SELECT `Condition`, `Sequence` FROM `InstallExecuteSequence` WHERE `Action`=''NativeTabBarLaunchAfterInstall''' | Where-Object { $null -ne $_ })
        $finalize = @(Get-TableRows $database 'SELECT `Sequence` FROM `InstallExecuteSequence` WHERE `Action`=''InstallFinalize''' | Where-Object { $null -ne $_ })
        $fileKeys = @(Get-TableRows $database 'SELECT `File` FROM `File`' | Where-Object { $null -ne $_ } | ForEach-Object { $_.StringData(1) })
        if ($launch.Count -ne 1 -or $launch[0].IntegerData(1) -ne 82 -or
            $launch[0].StringData(3) -ne '--native-setup-launch' -or
            $fileKeys -notcontains $launch[0].StringData(2) -or
            $sequence.Count -ne 1 -or $finalize.Count -ne 1 -or
            $sequence[0].StringData(1) -ne 'UILevel < 5 AND (NOT Installed OR REINSTALL) AND NOT REMOVE~="ALL"' -or
            $sequence[0].IntegerData(2) -le $finalize[0].IntegerData(1)) {
            throw "$resolved has an invalid post-install launch action"
        }

        $banners = @{}
        foreach ($row in (Get-TableRows $database 'SELECT `Control`, `Text`, `Control_Next` FROM `Control` WHERE `Dialog_`=''FinishedForm''' | Where-Object { $null -ne $_ })) {
            $banners[$row.StringData(1)] = $row
        }
        $ja = $properties['ProductLanguage'] -eq '1041'
        $installTitle = if ($ja) { [regex]::Unescape('\u30a4\u30f3\u30b9\u30c8\u30fc\u30eb\u304c\u5b8c\u4e86\u3057\u307e\u3057\u305f\u3002') } else { 'Installation Complete' }
        $removeTitle = if ($ja) { [regex]::Unescape('\u524a\u9664\u304c\u5b8c\u4e86\u3057\u307e\u3057\u305f\u3002') } else { 'Removal Complete' }
        if (!$banners['BannerTextRemove'] -or
            ($banners['BannerText'].StringData(2) -replace '^\{[^}]+\}', '') -cne $installTitle -or
            ($banners['BannerTextRemove'].StringData(2) -replace '^\{[^}]+\}', '') -cne $removeTitle -or
            $banners['BannerText'].StringData(3) -ne 'BannerTextRemove' -or
            $banners['BannerTextRemove'].StringData(3) -ne 'BannerBmp') {
            throw "$resolved must have separate localized installation and removal headings"
        }
        $visibility = @{}
        foreach ($row in (Get-TableRows $database 'SELECT `Control_`, `Action`, `Condition` FROM `ControlCondition` WHERE `Dialog_`=''FinishedForm''' | Where-Object { $null -ne $_ })) {
            $visibility[$row.StringData(1) + ':' + $row.StringData(2)] = $row.StringData(3)
        }
        foreach ($prefix in 'BannerText','BodyText') {
            if ($visibility["${prefix}:Show"] -ne 'REMOVE=""' -or $visibility["${prefix}:Hide"] -ne 'REMOVE<>""' -or
                $visibility["${prefix}Remove:Show"] -ne 'REMOVE<>""' -or $visibility["${prefix}Remove:Hide"] -ne 'REMOVE=""') {
                throw "$resolved has inconsistent completion text conditions for $prefix"
            }
        }

        $finishLaunch = @(Get-TableRows $database 'SELECT `Condition`, `Ordering` FROM `ControlEvent` WHERE `Dialog_`=''FinishedForm'' AND `Control_`=''CloseButton'' AND `Event`=''DoAction'' AND `Argument`=''NativeTabBarLaunchAfterInstall''' | Where-Object { $null -ne $_ })
        $finishClose = @(Get-TableRows $database 'SELECT `Ordering` FROM `ControlEvent` WHERE `Dialog_`=''FinishedForm'' AND `Control_`=''CloseButton'' AND `Event`=''EndDialog''' | Where-Object { $null -ne $_ })
        if ($finishLaunch.Count -ne 1 -or $finishClose.Count -ne 1 -or
            $finishLaunch[0].StringData(1) -ne '(NOT Installed OR REINSTALL) AND NOT REMOVE~="ALL"' -or
            $finishLaunch[0].IntegerData(2) -ge $finishClose[0].IntegerData(1)) {
            throw "$resolved must launch only when the success dialog closes in full UI"
        }

        # Script custom actions require a registered scripting engine even on a clean install.
        foreach ($row in @(Get-TableRows $database 'SELECT `Action`, `Type` FROM `CustomAction`' | Where-Object { $null -ne $_ })) {
            if (($row.IntegerData(2) -band 0x0F) -eq 6) {
                throw "$resolved requires VBScript: $($row.StringData(1))"
            }
        }
        $close = @(Get-TableRows $database 'SELECT `Type`, `Source`, `Target` FROM `CustomAction` WHERE `Action`=''NativeTabBarCloseRunningProcess''' | Where-Object { $null -ne $_ })
        $closeSequence = @(Get-TableRows $database 'SELECT `Sequence` FROM `InstallExecuteSequence` WHERE `Action`=''NativeTabBarCloseRunningProcess''' | Where-Object { $null -ne $_ })
        $validate = @(Get-TableRows $database 'SELECT `Sequence` FROM `InstallExecuteSequence` WHERE `Action`=''InstallValidate''' | Where-Object { $null -ne $_ })
        if ($close.Count -ne 1 -or $close[0].IntegerData(1) -ne 2 -or
            $close[0].StringData(2) -ne 'NativeTabBarCloseRunningProcessBinary' -or
            $close[0].StringData(3) -ne '"[TARGETDIR]NativeTabBar.exe" "[UserSID]"' -or
            $closeSequence.Count -ne 1 -or $validate.Count -ne 1 -or
            $closeSequence[0].IntegerData(1) -ge $validate[0].IntegerData(1)) {
            throw "$resolved must stop before InstallValidate if graceful shutdown fails"
        }
        $export = Join-Path $PSScriptRoot ('..\artifacts\installer-close-tests\' + [guid]::NewGuid().ToString('N'))
        New-Item -ItemType Directory -Path $export -Force | Out-Null
        # Compare the actual stream, not just its presence: EXE icon extraction
        # can corrupt ICO directory entries when the images use PNG encoding.
        $database.Export('Icon', [IO.Path]::GetFullPath($export), 'Icon.idt')
        $exportedIcon = Join-Path $export ('Icon\' + $productIcon + '.ibd')
        $sourceIcon = Join-Path $PSScriptRoot '..\NativeTabBar\NativeTabBar.ico'
        if ((Get-FileHash -LiteralPath $exportedIcon).Hash -ne (Get-FileHash -LiteralPath $sourceIcon).Hash) {
            throw "$resolved does not preserve the original application icon bytes"
        }
        $database.Export('Binary', [IO.Path]::GetFullPath($export), 'Binary.idt')
        if (Test-Path -LiteralPath (Join-Path $export 'Binary\NativeTabBarCloseRunningProcessScript.ibd')) {
            throw "$resolved still contains the old script stream"
        }
        $embedded = Join-Path $export 'Binary\NativeTabBarCloseRunningProcessBinary.ibd'
        $summary = $database.SummaryInformation(0)
        try { $template = $summary.Property(7).Split(';')[0] }
        finally { [void][Runtime.InteropServices.Marshal]::ReleaseComObject($summary) }
        $expectedMachine = switch ($template) {
            'Intel' { 0x014c }
            'x64' { 0x8664 }
            default { throw "Unsupported MSI platform: $template" }
        }
        $bytes = [IO.File]::ReadAllBytes($embedded)
        $pe = [BitConverter]::ToInt32($bytes, 0x3c)
        if ([BitConverter]::ToUInt32($bytes, $pe) -ne 0x4550 -or
            [BitConverter]::ToUInt16($bytes, $pe + 4) -ne $expectedMachine) {
            throw "$resolved has a close helper incompatible with $template"
        }
        & (Join-Path $PSScriptRoot 'InstallerCloseTests.ps1') -Executable $embedded
        Write-Output "Installer smoke test passed: $resolved"
    }
    finally {
        [Runtime.InteropServices.Marshal]::ReleaseComObject($database) | Out-Null
    }
}
[Runtime.InteropServices.Marshal]::ReleaseComObject($installer) | Out-Null