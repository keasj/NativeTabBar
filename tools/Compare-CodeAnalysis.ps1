<#
.SYNOPSIS
Compare two isolated MSVC /analyze output directories for the same project and toolset.
.DESCRIPTION
Counts unique lines per source file, function and rule. Line shifts alone do not
create a delta. Inspect both line lists for replacements within the same group.
Use -IncludeUnchanged for the whole inventory. No diagnostics are suppressed.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory=$true)][string]$Baseline,
    [Parameter(Mandatory=$true)][string]$Current,
    [switch]$IncludeUnchanged
)
$ErrorActionPreference = 'Stop'

function Read-AnalysisDirectory([string]$Directory) {
    $files = @(Get-ChildItem -LiteralPath $Directory -File -Recurse -Filter '*.nativecodeanalysis.xml')
    if (!$files.Count) { throw "No MSVC analysis XML in $Directory" }
    $groups = @{}
    foreach ($file in $files) {
        $xml = [xml][IO.File]::ReadAllText($file.FullName)
        if ($xml.DocumentElement.Name -ne 'DEFECTS') { throw "Unexpected analysis format in $file" }
        foreach ($item in $xml.SelectNodes('/DEFECTS/DEFECT')) {
            $path = Join-Path $item.SFA.FILEPATH $item.SFA.FILENAME
            $line = [int]$item.SFA.LINE
            if (!$item.DEFECTCODE -or $line -lt 1) { throw "Missing warning code or location in $file" }
            $key = "$path|$($item.FUNCTION)|$($item.DEFECTCODE)"
            if (!$groups.ContainsKey($key)) {
                $groups[$key] = [pscustomobject]@{
                    Path=$path; Function=$item.FUNCTION; Rule="C$($item.DEFECTCODE)"
                    Lines=[Collections.Generic.SortedSet[int]]::new()
                }
            }
            [void]$groups[$key].Lines.Add($line)
        }
    }
    return $groups
}

$before = Read-AnalysisDirectory $Baseline
$after = Read-AnalysisDirectory $Current
foreach ($key in @($before.Keys + $after.Keys | Sort-Object -Unique)) {
    $old = $before[$key]
    $new = $after[$key]
    $entry = if ($new) { $new } else { $old }
    $delta = $new.Lines.Count - $old.Lines.Count
    if ($delta -or $IncludeUnchanged) {
        [pscustomobject]@{
            Rule=$entry.Rule; Path=$entry.Path; Function=$entry.Function; Delta=$delta
            BaselineLines=$old.Lines -join ','; CurrentLines=$new.Lines -join ','
        }
    }
}
