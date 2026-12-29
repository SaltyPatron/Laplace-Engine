# One BLAKE3 handle per line, in probe order, including repeated keys.
# Compare the actual forward catalog entry against independent uncapped
# path and standing reads in a single snapshot of the populated database.
param(
    [Parameter(Mandatory)][string]$Database,
    [Parameter(Mandatory)][string]$Handles,
    [Parameter(Mandatory)][long]$ObservationFan,
    [string]$Psql = 'psql'
)
$ErrorActionPreference = 'Stop'
if ($ObservationFan -lt 1) { throw 'A positive per-key fan is required' }
$keys = @(Get-Content -LiteralPath $Handles)
if (!$keys.Count -or @($keys -notmatch '^[0-9a-f]{32}$').Count) { throw 'Invalid handle input' }
$catalog = Get-Content -Raw -LiteralPath "$PSScriptRoot/../src/db/sql_catalog.def"
$entry = [regex]::Match($catalog,'(?s)LP_SQL\(FORWARD_HOLDERS, 8,.*?(?=LP_SQL\()').Value
$statement = ([regex]::Matches($entry,'"([^"]*)"') | ForEach-Object { $_.Groups[1].Value }) -join ''
if (!$statement) { throw 'Missing FORWARD_HOLDERS catalog entry' }
$statement = $statement.Replace('@extschema@', 'public')
$array = '{' + ($keys -join ',') + '}'
$sql = @"
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
PREPARE verify_forward(blake3[],bigint,blake3[],smallint,smallint,smallint[],smallint[],smallint) AS
WITH actual AS MATERIALIZED ($statement),
paths AS MATERIALIZED (
    SELECT h.ordinal,h.entity,h.tier,p.mask::text AS mask,ST_AsEWKB(h.path) AS packed,h.kind,
           count(*) OVER (PARTITION BY h.ordinal,h.kind) AS n
    FROM laplace_holders(`$1, '{}'::blake3[], true, (-1)::smallint, -1::bigint,
                         3::smallint, NULL::smallint[], 0::smallint) h
    JOIN physicality p ON p.entity=h.entity AND p.tier=h.tier
), ids AS (
    SELECT array_agg(DISTINCT entity ORDER BY entity) AS a FROM paths
), standing AS (
    SELECT a[s.ordinal] AS entity, rating, deviation, volatility, matches
    FROM ids CROSS JOIN LATERAL laplace_standings(a) s
), expected AS (
    SELECT ordinal,p.entity,tier,mask,packed,kind,rating,deviation,volatility,matches
    FROM paths p LEFT JOIN standing s USING(entity)
    WHERE n<=`$2
), returned AS (
    SELECT ordinal,entity,tier,mask::text,ST_AsEWKB(path),kind,rating,deviation,volatility,matches
    FROM actual WHERE NOT hub
), markers AS (
    SELECT DISTINCT ordinal,kind FROM paths WHERE n>`$2
), overflow AS (
    SELECT ordinal,kind FROM actual WHERE hub
)
SELECT json_build_object(
    'paths',(SELECT count(*) FROM paths),
    'overflow_keys',(SELECT count(*) FROM markers WHERE kind=1),
    'missing',(SELECT count(*) FROM (TABLE expected EXCEPT ALL TABLE returned) d),
    'extra',(SELECT count(*) FROM (TABLE returned EXCEPT ALL TABLE expected) d),
    'missing_markers',(SELECT count(*) FROM (TABLE markers EXCEPT ALL TABLE overflow) d),
    'extra_markers',(SELECT count(*) FROM (TABLE overflow EXCEPT ALL TABLE markers) d),
    'testimony_markers',(SELECT count(*) FROM actual WHERE kind=1 AND hub),
    'observation_markers',(SELECT count(*) FROM actual WHERE kind<>1 AND hub)
);
EXECUTE verify_forward('$array',$ObservationFan,NULL,NULL,NULL,NULL,NULL,3);
ROLLBACK;
"@
$result = $sql | & $Psql -XwqAt -d $Database -v ON_ERROR_STOP=1
if ($LASTEXITCODE) { throw 'Live holder comparison failed' }
$result
$counts = $result | ConvertFrom-Json
if (!$counts.paths -or !$counts.overflow_keys) { throw 'No testimony group exceeded the observation fan' }
if ($counts.missing -or $counts.extra) { throw 'Forward paths or standings differ from stored evidence' }
if ($counts.missing_markers -or $counts.extra_markers) { throw 'Forward saturation differs from per-kind counts' }
