$ErrorActionPreference = 'Stop'

$repositoryRoot = Split-Path -Parent $PSScriptRoot
$violations = New-Object System.Collections.Generic.List[string]

# Git classifies binary files and excludes ignored build outputs, without an
# extension allowlist that could silently omit new source or configuration files.
$previousEncoding = [Console]::OutputEncoding
try {
    [Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)
    $entries = & git -C $repositoryRoot ls-files --cached --others --exclude-standard --eol -z
} finally { [Console]::OutputEncoding = $previousEncoding }
if ($LASTEXITCODE -ne 0) {
    throw 'Unable to enumerate repository files with Git.'
}

foreach ($entry in (($entries -join "`n").Split([char]0))) {
    if ([string]::IsNullOrEmpty($entry)) {
        continue
    }

    $fields = $entry.Split([char]9, 2)
    if ($fields.Length -ne 2) {
        throw ('Unexpected git ls-files output: ' + $entry)
    }
    if ($fields[0] -match 'attr/-text') {
        continue
    }

    $relativePath = $fields[1]
    $filePath = Join-Path $repositoryRoot $relativePath
    if (-not [System.IO.File]::Exists($filePath)) {
        continue
    }

    $bytes = [System.IO.File]::ReadAllBytes($filePath)
    # UTF-16 text commonly contains NUL bytes and Git can classify it as binary.
    if ($bytes.Length -ge 2 -and (
        ($bytes[0] -eq 0xff -and $bytes[1] -eq 0xfe) -or
        ($bytes[0] -eq 0xfe -and $bytes[1] -eq 0xff))) {
        $reader = [IO.StreamReader]::new([IO.MemoryStream]::new($bytes))
        try {
            if ($reader.ReadToEnd() -match '(?<!\r)\n|\r(?!\n)') {
                $violations.Add($relativePath + ' (LF-only or CR-only line ending)')
            }
        } finally { $reader.Dispose() }
        continue
    }
    # Git also labels CR-only text as -text; inspect control bytes before skipping.
    if ($fields[0] -match 'w/-text') {
        $binary = $false
        foreach ($value in $bytes) {
            if ($value -lt 32 -and $value -notin @(9, 10, 12, 13)) {
                $binary = $true
                break
            }
        }
        if ($binary) {
            continue
        }
    }
    for ($index = 0; $index -lt $bytes.Length; $index++) {
        $lfOnly = $bytes[$index] -eq 10 -and ($index -eq 0 -or $bytes[$index - 1] -ne 13)
        $crOnly = $bytes[$index] -eq 13 -and ($index + 1 -eq $bytes.Length -or $bytes[$index + 1] -ne 10)
        if ($lfOnly -or $crOnly) {
            $violations.Add($relativePath + ' (LF-only or CR-only line ending)')
            break
        }
    }
}

if ($violations.Count -gt 0) {
    Write-Error ("Non-CRLF line endings detected in repository text files:`r`n" + ($violations -join "`r`n"))
}
