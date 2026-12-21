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
$keys = @(Get-Content -LiteralPath $Handles)
if (!$keys.Count -or @($keys -notmatch '^[0-9a-f]{32}$').Count) { throw 'Invalid handle input' }
$catalog = Get-Content -Raw -LiteralPath "$PSScriptRoot/../src/db/sql_catalog.def"
$entry = [regex]::Match($catalog,'(?s)LP_SQL\(FORWARD_HOLDERS, 3,.*?(?=LP_SQL\()').Value
$statement = ([regex]::Matches($entry,'"([^"]*)"') | ForEach-Object { $_.Groups[1].Value }) -join ''
if (!$statement) { throw 'Missing FORWARD_HOLDERS catalog entry' }
$statement = $statement.Replace('@extschema@', 'public')
$array = '{' + ($keys -join ',') + '}'
$sql = @"
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
PREPARE verify_forward(blake3[],bigint,blake3[]) AS
WITH actual AS MATERIALIZED ($statement),
paths AS MATERIALIZED (
    SELECT ordinal,entity,tier,mask::text,ST_AsEWKB(path) AS packed
    FROM laplace_holders(`$1, '{}'::blake3[], true, (-1)::smallint, -1::bigint,
                         1::smallint, NULL::smallint[], 0::smallint)
), ids AS (
    SELECT array_agg(DISTINCT entity ORDER BY entity) AS a FROM paths
), standing AS (
    SELECT a[s.ordinal] AS entity, rating, deviation, volatility, matches
    FROM ids CROSS JOIN LATERAL laplace_standings(a) s
), expected AS (
    SELECT ordinal,p.entity,tier,mask,packed,rating,deviation,volatility,matches
    FROM paths p LEFT JOIN standing s USING(entity)
), returned AS (
    SELECT ordinal,entity,tier,mask::text,ST_AsEWKB(path),rating,deviation,volatility,matches
    FROM actual WHERE kind=1 AND NOT hub
), observations AS MATERIALIZED (
    SELECT ordinal,entity,tier,mask::text,ST_AsEWKB(path),kind,hub
    FROM laplace_holders_with_standings(`$1, '{}'::blake3[], true, (-1)::smallint,
                                       `$2, 2::smallint, NULL::smallint[], 0::smallint, NULL::blake3[])
), nominated AS (
    SELECT ordinal,entity,tier,mask::text,ST_AsEWKB(path),kind,hub FROM actual WHERE kind<>1
)
SELECT json_build_object(
    'paths',(SELECT count(*) FROM expected),
    'overflow_keys',(SELECT count(*) FROM (SELECT ordinal FROM expected GROUP BY ordinal HAVING count(*)>`$2) g),
    'missing',(SELECT count(*) FROM (TABLE expected EXCEPT ALL TABLE returned) d),
    'extra',(SELECT count(*) FROM (TABLE returned EXCEPT ALL TABLE expected) d),
    'missing_observations',(SELECT count(*) FROM (TABLE observations EXCEPT ALL TABLE nominated) d),
    'extra_observations',(SELECT count(*) FROM (TABLE nominated EXCEPT ALL TABLE observations) d),
    'observation_paths',(SELECT count(*) FROM nominated WHERE NOT hub),
    'testimony_markers',(SELECT count(*) FROM actual WHERE kind=1 AND hub),
    'observation_markers',(SELECT count(*) FROM actual WHERE kind<>1 AND hub)
);
EXECUTE verify_forward('$array',$ObservationFan,NULL);
ROLLBACK;
"@
$result = $sql | & $Psql -XwqAt -d $Database -v ON_ERROR_STOP=1
if ($LASTEXITCODE) { throw 'Live holder comparison failed' }
$result
$counts = $result | ConvertFrom-Json
if (!$counts.paths -or !$counts.overflow_keys) { throw 'No testimony group exceeded the observation fan' }
if ($counts.missing -or $counts.extra -or $counts.testimony_markers) { throw 'Forward testimony differs from stored evidence' }
if ($counts.missing_observations -or $counts.extra_observations) { throw 'Forward nominations differ from scoped holder semantics' }
