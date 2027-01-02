$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '../tools/ShellRegression.Common.ps1')
$root = Join-Path $PSScriptRoot ('../artifacts/shell-gate-tests/' + [guid]::NewGuid().ToString('N'))
$evidence = Join-Path $root 'evidence'
New-Item -ItemType Directory -Path $evidence -Force | Out-Null
$utf8 = [Text.UTF8Encoding]::new($false)
& git -C $root init --quiet
if ($LASTEXITCODE -ne 0) { throw 'fixture git init failed' }
[IO.File]::WriteAllText((Join-Path $root '.gitignore'), "evidence/`n", $utf8)
$source = Join-Path $root 'source.txt'
[IO.File]::WriteAllText($source, 'original', $utf8)
# Ordinal ordering must not depend on PowerShell's culture-aware Sort-Object.
foreach ($name in @('README_jp.md','README.md','setup_en.txt','setup.txt')) {
    [IO.File]::WriteAllText((Join-Path $root $name), $name, $utf8)
}
$expectedLines = foreach ($name in @('.gitignore','README.md','README_jp.md','setup.txt','setup_en.txt','source.txt')) {
    $name + ':' + (Get-FileHash -LiteralPath (Join-Path $root $name)).Hash
}
$sha = [Security.Cryptography.SHA256]::Create()
try { $expectedFingerprint = ([BitConverter]::ToString($sha.ComputeHash($utf8.GetBytes(($expectedLines -join "`n"))))).Replace('-','') }
finally { $sha.Dispose() }
if ((Get-ShellRegressionFingerprint $root) -ne $expectedFingerprint) { throw 'Fingerprint does not use ordinal path order' }
Write-Output 'PASS ordinal fingerprint ordering'
$name = ([string][char]0x78ba) + [char]0x8a8d + '.md'
[IO.File]::WriteAllText((Join-Path $root $name), 'fixture', $utf8)
$originalEncoding = [Console]::OutputEncoding
try {
    [Console]::OutputEncoding = $utf8
    $expected = Get-ShellRegressionFingerprint $root
    if ($expected -eq $expectedFingerprint) { throw 'Untracked Japanese file missing from fingerprint.' }
    [Console]::OutputEncoding = [Text.Encoding]::GetEncoding(932)
    foreach ($tracked in @($false, $true)) {
        if ($tracked) {
            & git -C $root add -- $name
            if ($LASTEXITCODE -ne 0) { throw 'Could not stage fixture.' }
        }
        if ((Get-ShellRegressionFingerprint $root) -ne $expected) { throw 'Fingerprint changed with encoding or staging.' }
        if ([Console]::OutputEncoding.CodePage -ne 932) { throw 'Fingerprint changed console encoding.' }
    }
} finally { [Console]::OutputEncoding = $originalEncoding }
Write-Output 'PASS Japanese filename fingerprint under UTF-8 and CP932'
$exe = Join-Path $evidence 'payload.exe'
[IO.File]::WriteAllText($exe, 'payload', $utf8)
$reportPath = Join-Path $evidence 'result.json'
$checks = foreach ($name in @('build-tests','build-debug','unit-tests','last-tab-close','selected-folder-deleted','selected-folder-deleted-no-location','deleted-neighbor-normal-close','deleted-neighbor-special-close','detach-overlap','selection','folder-absorption','control-panel-absorption','cached-normal-reuse','control-panel-desktop-burst','external-first-host','external-independence-add','external-independence-reuse','this-pc-absorption','recycle-bin-absorption','network-absorption')) {
    # Keep the script ASCII-compatible with Windows PowerShell 5.1.
    $log = Join-Path $evidence ("$name-" + [char]0x65e5 + [char]0x672c + '.log')
    [IO.File]::WriteAllText($log, 'passed', $utf8)
    @{name=$name;exitCode=0;log=$log;sha256=(Get-FileHash $log).Hash}
}
$record = @{schemaVersion=1;status='Passed';sourceFingerprint=(Get-ShellRegressionFingerprint $root);applicationSha256=(Get-FileHash $exe).Hash;checks=@($checks)}
$baseline = $record | ConvertTo-Json -Depth 6
function Restore-Report { [IO.File]::WriteAllText($reportPath, $baseline, $utf8) }
function Assert-Rejected {
    param([string]$Name)
    $rejected = $false
    try { Assert-ShellRegressionEvidence $root $reportPath $exe } catch { $rejected = $true }
    if (-not $rejected) { throw "Gate incorrectly accepted: $Name" }
    Write-Output "PASS rejects $Name"
}
Assert-Rejected 'missing evidence'
Restore-Report
Assert-ShellRegressionEvidence $root $reportPath $exe
Write-Output 'PASS accepts complete matching evidence'
[IO.File]::WriteAllText($source, 'changed', $utf8)
Assert-Rejected 'changed source'
[IO.File]::WriteAllText($source, 'original', $utf8)
[IO.File]::WriteAllText($exe, 'different payload', $utf8)
Assert-Rejected 'changed executable'
[IO.File]::WriteAllText($exe, 'payload', $utf8)
foreach ($mutation in @('failed','missing-case','duplicate-case','failed-case')) {
    $test = $baseline | ConvertFrom-Json
    switch ($mutation) {
        'failed' { $test.status='Failed' }
        'missing-case' { $test.checks=@($test.checks | Where-Object name -ne 'control-panel-desktop-burst') }
        'duplicate-case' { $test.checks += $test.checks[0] }
        'failed-case' { $test.checks[0].exitCode=1 }
    }
    [IO.File]::WriteAllText($reportPath, ($test | ConvertTo-Json -Depth 6), $utf8)
    Assert-Rejected $mutation
}
foreach ($field in 'schemaVersion','status','sourceFingerprint','applicationSha256','checks','name','log','sha256','combined-names') {
    $test = $baseline | ConvertFrom-Json
    switch ($field) {
        'schemaVersion' { $test.schemaVersion = $true }
        'checks' { $test.checks = $test.checks[0] }
        'combined-names' {
            $test.checks[0].name = @($test.checks.name)
            $test.checks = @($test.checks[0])
        }
        { $_ -in 'name','log','sha256' } { $test.checks[0].$field = @($test.checks[0].$field) }
        default { $test.$field = @() }
    }
    [IO.File]::WriteAllText($reportPath, ($test | ConvertTo-Json -Depth 6), $utf8)
    Assert-Rejected "invalid type for $field"
}
# Insert literal JSON because Windows PowerShell serializes 0.0 as integer 0.
$test = $baseline | ConvertFrom-Json
$test.checks[0].exitCode = 'invalid-code'
$template = $test | ConvertTo-Json -Depth 6
foreach ($invalidCode in 'false', '"0"', 'null', '0.0', '[0]', '[]') {
    [IO.File]::WriteAllText($reportPath, $template.Replace('"invalid-code"', $invalidCode), $utf8)
    Assert-Rejected "non-integer exit code $invalidCode"
}
Restore-Report
[IO.File]::WriteAllText($checks[0].log, 'changed log', $utf8)
Assert-Rejected 'changed log'
[IO.File]::WriteAllText($checks[0].log, 'passed', $utf8)
$test = $baseline | ConvertFrom-Json
$test.checks[0].log = Join-Path $evidence 'absent.log'
[IO.File]::WriteAllText($reportPath, ($test | ConvertTo-Json -Depth 6), $utf8)
Assert-Rejected 'missing log'
[IO.File]::WriteAllText($reportPath, '{invalid', $utf8)
Assert-Rejected 'malformed JSON'
Restore-Report
Assert-ShellRegressionEvidence $root $reportPath $exe
foreach ($name in @('last-tab-close','selected-folder-deleted','selected-folder-deleted-no-location','deleted-neighbor-normal-close','deleted-neighbor-special-close','cached-normal-reuse','external-first-host','external-independence-add','external-independence-reuse','this-pc-absorption','recycle-bin-absorption','network-absorption')) {
    foreach ($mutation in @('missing', 'duplicate', 'failed', 'changed-log', 'missing-log')) {
        $test = $baseline | ConvertFrom-Json
        $cached = $test.checks | Where-Object name -eq $name
        switch ($mutation) {
            'missing' { $test.checks = @($test.checks | Where-Object name -ne $name) }
            'duplicate' { $test.checks += $cached }
            'failed' { $cached.exitCode = 1 }
            'changed-log' { [IO.File]::WriteAllText($cached.log, 'changed', $utf8) }
            'missing-log' { $cached.log = Join-Path $evidence 'absent-cached.log' }
        }
        [IO.File]::WriteAllText($reportPath, ($test | ConvertTo-Json -Depth 6), $utf8)
        Assert-Rejected "$name $mutation"
        $original = $checks | Where-Object name -eq $name
        [IO.File]::WriteAllText($original.log, 'passed', $utf8)
    }
}
Restore-Report
Assert-ShellRegressionEvidence $root $reportPath $exe
Write-Output 'PASS all Shell regression gate tests'
