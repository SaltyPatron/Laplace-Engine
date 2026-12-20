# Run against the populated database. Supply aliases and a known translation
# from its witnessed language-code and lexicalization records.
param(
    [Parameter(Mandatory)][string]$Executable,
    [Parameter(Mandatory)][string]$Database,
    [Parameter(Mandatory)][string]$Word,
    [Parameter(Mandatory)][string]$Source,
    [Parameter(Mandatory)][string]$Target,
    [Parameter(Mandatory)][string]$Equivalent,
    [Parameter(Mandatory)][string]$Expected,
    [Parameter(Mandatory)][string]$Unsupported,
    [string]$Firmware = "$PSScriptRoot/../firmware/program.firmware"
)
$ErrorActionPreference = 'Stop'
function Read-Translation([string]$Term, [string[]]$Targets) {
    $reply = & $Executable translate -d $Database --firmware $Firmware -n 1 $Term $Source @Targets
    if ($LASTEXITCODE) { throw "Translation failed for $Term" }
    $reply
}
$aliases = [regex]::Escape($Target) + '|' + [regex]::Escape($Equivalent)
function Get-TargetWords([string[]]$Lines, [string[]]$Targets) {
    $i = 0
    foreach ($line in $Lines) {
        if ($line -cmatch "^\s{4}($aliases)\s+(.+)$") {
            if ($matches[1] -cne $Targets[$i]) { throw "Wrong target at index $i" }
            $matches[2].Trim()
            $i++
        }
    }
    if ($i -ne $Targets.Count) { throw "Requested $($Targets.Count) targets, received $i" }
}
$short = @($Equivalent, $Target)
$wide = @($Target) * 67 + @($Equivalent)
$words = @(Get-TargetWords (Read-Translation $Word $short) $short)
if ($Expected -cnotin ($words[0] -split ', ')) { throw "Expected attested translation $Expected" }
$more = @(Get-TargetWords (Read-Translation $Word $wide) $wide)
foreach ($row in ($words + $more)) {
    if ($row -cne $words[0]) { throw "Word rank or membership depends on target order or width" }
}
$empty = Read-Translation $Unsupported $short
if (!($empty -match 'no lexicalization') -or ($empty -cmatch "^\s{4}($aliases)\s+")) {
    throw "Unsupported source word unexpectedly produced a translation"
}
$text = & $Executable text (('abc ' * 120) + 'x')
if ($LASTEXITCODE) { throw "Text inspection failed" }
$part = @($text | Where-Object { $_ -match '^\s+\[\d+\]' })
if ($part.Count -ne 121 -or !($text -match '^parts\s+121$')) { throw "Incomplete text decomposition" }
"Verified $($short.Count + $wide.Count) target rows, missing source and $($part.Count) text parts"
