$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$fixture = Join-Path $root ('artifacts/line-ending-tests/' + [guid]::NewGuid().ToString('N'))
$tools = New-Item -ItemType Directory -Path (Join-Path $fixture 'tools') -Force
Copy-Item -LiteralPath (Join-Path $root '.gitattributes') -Destination $fixture
$script = Join-Path $tools.FullName 'Check-LineEndings.ps1'
Copy-Item -LiteralPath (Join-Path $root 'tools/Check-LineEndings.ps1') -Destination $script
& git -C $fixture init --quiet
if ($LASTEXITCODE -ne 0) { throw 'Could not initialize test repository.' }

# A binary attribute takes precedence even when the bytes resemble UTF-16 text.
[IO.File]::WriteAllText((Join-Path $fixture 'sample.png'), "binary`n", [Text.Encoding]::Unicode)
foreach ($encoding in @([Text.Encoding]::Unicode, [Text.Encoding]::BigEndianUnicode)) {
    foreach ($separator in @("`r`n", "`n", "`r")) {
        # U+010A contains a 0A byte but is not a line feed.
        $content = [string][char]0x010A + $separator + 'end'
        [IO.File]::WriteAllText((Join-Path $fixture 'sample.md'), $content, $encoding)
        try {
            $ErrorActionPreference = 'Continue'
            $output = & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $script 2>&1
            $code = $LASTEXITCODE
        } finally { $ErrorActionPreference = 'Stop' }
        if ($separator -eq "`r`n") {
            if ($code -ne 0) { throw "Valid CRLF or binary fixture rejected: $output" }
        } elseif ($code -eq 0 -or ($output -join "`n") -notmatch 'sample\.md') {
            throw "Missing line-ending violation for $($encoding.WebName): $output"
        }
    }
}
Write-Output 'PASS UTF-16 LE and BE, CRLF, lone CR/LF, and binary attribute'

# Keep the filename ASCII in this script for Windows PowerShell 5.1.
$name = ([string][char]0x78ba) + [char]0x8a8d + '.md'
$path = Join-Path $fixture $name
[IO.File]::WriteAllText((Join-Path $fixture 'sample.md'), "valid`r`n")
$originalEncoding = [Console]::OutputEncoding
try {
    foreach ($tracked in @($false, $true)) {
        [IO.File]::WriteAllText($path, "valid`r`n")
        if ($tracked) {
            & git -C $fixture add -- $name
            if ($LASTEXITCODE -ne 0) { throw 'Could not stage fixture.' }
        }
        foreach ($codePage in @(65001, 932)) {
            [Console]::OutputEncoding = [Text.Encoding]::GetEncoding($codePage)
            [IO.File]::WriteAllText($path, "valid`r`n")
            & $script
            [IO.File]::WriteAllText($path, "invalid`n")
            $detected = $false
            try { & $script } catch { $detected = $_.Exception.Message.Contains($name) }
            if (!$detected) { throw "Missed LF in Japanese filename (code page $codePage, tracked=$tracked)." }
            if ([Console]::OutputEncoding.CodePage -ne $codePage) { throw 'Checker changed console encoding.' }
        }
    }
} finally { [Console]::OutputEncoding = $originalEncoding }
Write-Output 'PASS Japanese tracked and untracked filenames under UTF-8 and CP932'
