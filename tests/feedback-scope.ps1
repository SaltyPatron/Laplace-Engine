# Compare installed turn receipts with the database operator on a known contrast.
# Read-only. Run locally as a developer authorized to inspect the full dev corpus.
param(
    [Parameter(Mandatory)][string]$Occurrence,
    [Parameter(Mandatory)][ValidatePattern('^[0-9a-f]{32}$')][string]$WitnessA,
    [Parameter(Mandatory)][ValidatePattern('^[0-9a-f]{32}$')][string]$WitnessB,
    [string]$Client = 'laplace',
    [string]$FirmwarePath
)
$ErrorActionPreference = 'Stop'
if ($WitnessA -eq $WitnessB) { throw 'Use two different witnesses' }
$where = & $Client --where | ConvertFrom-Json
if ($LASTEXITCODE -ne 0 -or !$where.executable) { throw 'Cannot resolve installed client' }
$firmware = if ($FirmwarePath) { (Resolve-Path -LiteralPath $FirmwarePath).Path } else {
    Join-Path (Split-Path $where.resolved.firmware) 'coding.firmware'
}
$databaseArgs = @('-X','-w','-qAt','-v','ON_ERROR_STOP=1','-h',$where.database_host,
    '-d',$where.database,'-U',$where.database_role,'-v',"term=$Occurrence",
    '-v',"a=$WitnessA",'-v',"b=$WitnessB")
$sql = @'
BEGIN READ ONLY;
WITH scopes(label,allowed) AS (
    VALUES ('unscoped',NULL::blake3[]), ('empty',ARRAY[]::blake3[]),
           ('first',ARRAY[:'a'::blake3]), ('second',ARRAY[:'b'::blake3]),
           ('both',ARRAY[:'a'::blake3,:'b'::blake3])
)
SELECT json_build_object('label',label,'id',s.id::text,'contrast',s.loss_contrast)
FROM scopes CROSS JOIN LATERAL laplace_salience(ARRAY[laplace_id(:'term')],allowed) s;
COMMIT;
'@
$rows = $sql | & psql @databaseArgs
if ($LASTEXITCODE -ne 0 -or $rows.Count -ne 5) { throw 'Expected five database controls' }
$reference = @{}
foreach ($row in $rows) {
    $control = $row | ConvertFrom-Json
    $reference[$control.label] = $control
}
if ($reference.empty.contrast -ne 0) { throw 'Explicit empty scope included outcomes' }
if ($reference.first.contrast -eq $reference.second.contrast) {
    throw 'Choose a distinguishing occurrence. These two witnesses give the same contrast.'
}
$priorConfig = $env:LAPLACE_CONFIG
try {
    $env:LAPLACE_CONFIG = $where.configuration
    $incorrect = @()
    $scopes = [ordered]@{unscoped=$null; first=$WitnessA; second=$WitnessB; both="$WitnessA,$WitnessB"}
    foreach ($label in $scopes.Keys) {
        $options = @()
        if ($scopes[$label]) { $options = @('--witness-ids',$scopes[$label]) }
        $events = & $where.executable turn --read --seed 1 --firmware $firmware --receipt-stdout @options -- $Occurrence
        if ($LASTEXITCODE -ne 0) { throw "Turn failed for $label" }
        $events = @($events | ForEach-Object { $_ | ConvertFrom-Json })
        $resolve = @($events | Where-Object { $_.roles })
        $expected = $reference[$label]
        $match = @($resolve.roles | Where-Object { $_.id -eq $expected.id })
        if ($resolve.Count -ne 1 -or $match.Count -ne 1 -or $null -eq $match[0].loss_contrast) {
            throw "Expected one recorded occurrence with loss contrast for $label"
        }
        $actual = $match[0].loss_contrast
        $same = ($actual -eq $expected.contrast) -and ($resolve[0].scoped -eq ($null -ne $scopes[$label]))
        if (!$same) { $incorrect += $label }
        [pscustomobject]@{Selection=$label; Database=$expected.contrast; Receipt=$actual; Match=$same}
    }
    if ($incorrect.Count) { throw "Scope parity failed for $($incorrect -join ', ')" }
} finally {
    $env:LAPLACE_CONFIG = $priorConfig
}
