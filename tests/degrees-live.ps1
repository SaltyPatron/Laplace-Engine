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
    $options = @('degrees','-d',$Database,'--firmware',$Firmware,'--hops',$Depth,'--batch',$Width)
    if ($WidthOfFan -gt 0) { $options += @('--fan',$WidthOfFan) }
    $options += $Origin
    if ($Destination) { $options += $Destination }
    $reply = & $Executable @options
    $status = $LASTEXITCODE
    $rows = @($reply | Where-Object { $_ -match '^\s*[\d.eE+\-]+\s+\d+\s+' -and $_ -notmatch 'entities expanded' })
    if ($Expected) {
        if ($status -ne 0 -or !$rows.Count) { throw "Grounded query failed at width $Width" }
    } elseif ($status -ne 1 -or $rows.Count -or !($reply -match '^no chain within')) {
        throw "Unexpected answer or failed probe for $Destination at depth $Depth"
    }
    if ($CompetingGoal -and $Destination -ceq $CompetingGoal -and $Depth -eq 1 -and !$Expected) {
        $rankLine = @($reply | Where-Object { $_ -match '^best rejected final-hop rank ' })
        if ($rankLine.Count -ne 1 -or $rankLine[0] -notmatch '^best rejected final-hop rank (\d+) ') {
            throw 'Missing rank of the qualified direct strand'
        }
        $rank = [int]$Matches[1]
        if ($rank -le $WidthOfFan -or $rank -gt $Fan) { throw 'Rejected rank is outside the measured range' }
        if ($WidthOfFan -eq 1) {
            if ($rank -gt 2) { Read-DegreeRows 1 1 $Destination $false ($rank-1) }
            $admitted = @(Read-DegreeRows 1 1 $Destination $true $rank)
            # On the shipped profiles, omitted fan asks for all eligible
            # paths in scope. It must find the same direct strand even
            # when that strand lost the per-origin rank competition.
            $unranked = @(Read-DegreeRows 1 1 $Destination $true 0)
            if (($unranked -join ' ') -cne ($admitted -join ' ')) {
                throw 'Direct endpoint intersection changed the best strand'
            }
            if ($admitted.Count -ne 1 -or !$admitted[0].TrimEnd().EndsWith($Destination,[StringComparison]::Ordinal)) {
                throw 'The reported rank did not admit the direct goal'
            }
        }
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
