$ErrorActionPreference = 'Stop'
$compare = Join-Path $PSScriptRoot '../tools/Compare-CodeAnalysis.ps1'
$root = Join-Path $PSScriptRoot ('../artifacts/analysis-tests/' + [guid]::NewGuid().ToString('N'))
$before = New-Item -ItemType Directory -Path (Join-Path $root 'before')
$after = New-Item -ItemType Directory -Path (Join-Path $root 'after')
function Write-AnalysisFixture($Directory, [int[]]$Lines) {
    $items = foreach ($line in $Lines) {
        "<DEFECT><SFA><FILEPATH>C:\src\</FILEPATH><FILENAME>test.h</FILENAME><LINE>$line</LINE></SFA><DEFECTCODE>6011</DEFECTCODE><FUNCTION>check</FUNCTION></DEFECT>"
    }
    $xml = "<DEFECTS>$($items -join '')</DEFECTS>"
    [IO.File]::WriteAllText((Join-Path $Directory 'test.nativecodeanalysis.xml'), $xml)
}
Write-AnalysisFixture $before @(12,12)
$rejected = $false
try { & $compare $before $after } catch { $rejected = $_.Exception.Message -like 'No MSVC analysis XML*' }
if (!$rejected) { throw 'Missing analysis accepted' }
Write-AnalysisFixture $after @(15)
if (@(& $compare $before $after).Count) { throw 'Repeated or shifted diagnostic changed the count' }
Write-AnalysisFixture $after @(19,15,19)
$result = @(& $compare $before $after)
if ($result.Count -ne 1 -or $result[0].Delta -ne 1 -or $result[0].BaselineLines -ne '12' -or
    $result[0].CurrentLines -ne '15,19') { throw 'Incorrect diagnostic delta' }
Write-AnalysisFixture $before @()
if ((& $compare $before $after).Delta -ne 2 -or (& $compare $after $before).Delta -ne -2) {
    throw 'New or removed rule missed'
}
Write-Output 'PASS MSVC analysis comparison'
