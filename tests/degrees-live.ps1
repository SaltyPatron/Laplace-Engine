# A read-only check on an actual substrate. Supply words and a witnessed
# route using the selected firmware. Compare rows, not elapsed times.
param(
    [Parameter(Mandatory)][string]$Executable,
    [Parameter(Mandatory)][string]$Database,
    [Parameter(Mandatory)][string]$Origin,
    [Parameter(Mandatory)][string]$Goal,
    [Parameter(Mandatory)][string]$Unsupported,
    [Parameter(Mandatory)][int]$Hops,
    [Parameter(Mandatory)][int]$Fan,
    [string]$CompetingGoal,
    [string]$Firmware = "$PSScriptRoot/../firmware/program.firmware"
)
$ErrorActionPreference = 'Stop'
if ($Hops -lt 1 -or $Fan -lt 1) { throw 'Use a positive depth and fan for the grounded route' }
function Read-DegreeRows([int]$Width, [int]$Depth, [string]$Destination, [bool]$Expected, [int]$WidthOfFan=$Fan) {
    $options = @('degrees','-d',$Database,'--firmware',$Firmware,'--fan',$WidthOfFan,'--hops',$Depth,'--batch',$Width,$Origin)
    if ($Destination) { $options += $Destination }
    $reply = & $Executable @options
    $status = $LASTEXITCODE
    $rows = @($reply | Where-Object { $_ -match '^\s*[\d.eE+\-]+\s+\d+\s+' -and $_ -notmatch 'entities expanded' })
    if ($Expected) {
        if ($status -ne 0 -or !$rows.Count) { throw "Grounded query failed at width $Width" }
    } elseif ($status -ne 1 -or $rows.Count -or !($reply -match '^no chain within')) {
        throw "Unexpected answer or failed probe for $Destination at depth $Depth"
    }
    return $rows
}
$baseline = @(Read-DegreeRows 1 $Hops '' $true)
$route = @(Read-DegreeRows 1 $Hops $Goal $true)
if ($route.Count -ne 1 -or $route[0] -notmatch "^\s*\S+\s+$Hops\s+" -or
    !$route[0].TrimEnd().EndsWith($Goal,[StringComparison]::Ordinal)) { throw 'Unexpected goal chain' }
foreach ($width in 2,64) {
    $rows = @(Read-DegreeRows $width $Hops '' $true)
    $target = @(Read-DegreeRows $width $Hops $Goal $true)
    if (($rows -join "`n") -cne ($baseline -join "`n") -or ($target -join "`n") -cne ($route -join "`n")) {
        throw "Batch-dependent chain at width $width"
    }
}
Read-DegreeRows 2 ($Hops-1) $Goal $false
Read-DegreeRows 2 $Hops $Unsupported $false
# Supply a real direct target outranked by another strand. Restricting
# the last hop to the goal before ranking would make both reads succeed.
if ($CompetingGoal) {
    Read-DegreeRows 2 1 $CompetingGoal $false 1
    Read-DegreeRows 2 1 $CompetingGoal $true $Fan
}
$baseline
$route
