# Shared evidence checks. Dot-source; does not change repository or desktop state.
function Get-ShellRegressionFingerprint {
    param([Parameter(Mandatory=$true)][string]$Root)
    $previousEncoding = [Console]::OutputEncoding
    try {
        [Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)
        $paths = @(& git -C $Root -c core.quotepath=false ls-files --cached --others --exclude-standard)
    } finally { [Console]::OutputEncoding = $previousEncoding }
    if ($LASTEXITCODE -ne 0) { throw 'Cannot enumerate regression inputs with git.' }
    $sortedPaths = [Collections.Generic.SortedSet[string]]::new([StringComparer]::Ordinal)
    foreach ($path in $paths) { [void]$sortedPaths.Add($path) }
    $lines = foreach ($path in $sortedPaths) {
        $file = Join-Path $Root $path
        if (-not (Test-Path -LiteralPath $file -PathType Leaf)) { throw "Missing regression input: $path" }
        $path.Replace('\','/') + ':' + (Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash
    }
    $sha = [Security.Cryptography.SHA256]::Create()
    try { return ([BitConverter]::ToString($sha.ComputeHash([Text.Encoding]::UTF8.GetBytes(($lines -join "`n"))))).Replace('-','') }
    finally { $sha.Dispose() }
}

function Assert-ShellRegressionEvidence {
    param(
        [Parameter(Mandatory=$true)][string]$Root,
        [Parameter(Mandatory=$true)][string]$Report,
        [Parameter(Mandatory=$true)][string]$Executable
    )
    if (-not (Test-Path -LiteralPath $Report -PathType Leaf)) {
        throw "Live Shell regression evidence is missing. Run tools/Invoke-ShellRegression.ps1: $Report"
    }
    $record = Get-Content -LiteralPath $Report -Raw -Encoding UTF8 | ConvertFrom-Json
    # PowerShell comparisons filter arrays and coerce booleans. Validate scalar types first.
    if (($record.schemaVersion -isnot [int] -and $record.schemaVersion -isnot [long]) -or
        $record.schemaVersion -ne 1 -or $record.status -isnot [string] -or $record.status -ne 'Passed') {
        throw 'Live Shell regression did not pass.'
    }
    if ($record.sourceFingerprint -isnot [string] -or $record.applicationSha256 -isnot [string] -or
        $record.checks -isnot [array]) { throw 'Invalid Shell regression record.' }
    foreach ($check in $record.checks) {
        if ($check.name -isnot [string] -or $check.log -isnot [string] -or $check.sha256 -isnot [string]) {
            throw 'Invalid Shell regression check.'
        }
    }
    if ($record.sourceFingerprint -ne (Get-ShellRegressionFingerprint $Root)) { throw 'Source changed since live Shell regression; rerun it.' }
    if ($record.applicationSha256 -ne (Get-FileHash -LiteralPath $Executable -Algorithm SHA256).Hash) {
        throw 'Executable changed since live Shell regression; rerun against this exact payload.'
    }
    foreach ($name in @('build-tests','build-debug','unit-tests','last-tab-close','selected-folder-deleted','selected-folder-deleted-no-location','deleted-neighbor-normal-close','deleted-neighbor-special-close','detach-overlap','selection','folder-absorption','control-panel-absorption','cached-normal-reuse','control-panel-desktop-burst','external-first-host','external-independence-add','external-independence-reuse','this-pc-absorption','recycle-bin-absorption','network-absorption')) {
        $cases = @($record.checks | Where-Object name -eq $name)
        if ($cases.Count -ne 1) { throw "Missing/failed regression check: $name" }
        $code = $cases[0].exitCode
        if (($code -isnot [int] -and $code -isnot [long]) -or $code -ne 0) {
            throw "Missing/failed regression check: $name"
        }
        $log = $cases[0].log
        if (-not (Test-Path -LiteralPath $log -PathType Leaf) -or
            (Get-FileHash -LiteralPath $log -Algorithm SHA256).Hash -ne $cases[0].sha256) {
            throw "Regression log missing or changed: $name"
        }
    }
}
