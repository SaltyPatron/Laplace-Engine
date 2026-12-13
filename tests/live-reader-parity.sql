\set ON_ERROR_STOP on
\timing on
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SET LOCAL statement_timeout='240s';
SET LOCAL max_parallel_workers_per_gather=3;
-- One deterministic representative per nonempty partition, witness,
-- outcome and repetition stratum. Include every source for each selected claim.
WITH strata AS (
    SELECT tableoid::regclass::text as part,witness::text as source,
           CASE WHEN score=0 then 'loss' when score=1 then 'win' else 'fractional' end as outcome, games>1 as repeated, count(*) as rows,
           min(claim::text collate "C") as id
    FROM attestation WHERE claim<>witness GROUP BY 1,2,3,4
)
SELECT array_agg(DISTINCT id ORDER BY id) AS ids, count(*) AS strata_count,
       count(DISTINCT source) AS source_count, sum(rows) AS testimony_count
FROM strata
\gset
\echo :source_count witnesses :testimony_count rows :strata_count strata

-- EXCEPT ALL catches omissions, changed values and duplicate results.
-- Ordered geometry bytes preserve the carrier and every vertex flag.
-- laplace_attested rolls up per witness and returns total wins.
WITH input AS MATERIALIZED (SELECT :'ids'::blake3[] ids),
keys AS MATERIALIZED (SELECT id, ord FROM input,unnest(ids) WITH ORDINALITY AS k(id,ord)),
base_e AS MATERIALIZED (SELECT k.ord,e.id,st_asewkb(e.coord),e.hilbert,e.mask
    FROM keys k
    CROSS JOIN LATERAL (SELECT * FROM entity WHERE id=k.id OFFSET 0) e),
read_e AS MATERIALIZED (SELECT ordinal,id,st_asewkb(coord),hilbert,mask FROM input,laplace_entities(ids)),
base_p AS MATERIALIZED (SELECT k.ord,p.entity,tier,st_asewkb(path),mask FROM keys k
    CROSS JOIN LATERAL (SELECT * FROM physicality WHERE entity=k.id OFFSET 0) p),
read_p AS MATERIALIZED (SELECT ordinal,entity,tier,st_asewkb(path),mask FROM input,laplace_physicalities(ids)),
base_c AS MATERIALIZED (SELECT k.ord,c.claim,rating,deviation,volatility,matches FROM keys k
    CROSS JOIN LATERAL (SELECT * FROM consensus WHERE claim=k.id OFFSET 0) c),
read_c AS MATERIALIZED (SELECT ordinal,claim,rating,deviation,volatility,matches FROM input,laplace_standings(ids)),
base_a AS MATERIALIZED (SELECT a.claim,a.witness,sum(a.games)::float8,sum(a.tokens)::float8,sum(a.games*a.score),coalesce(min(nullif(a.position,0)),0),r.trust FROM keys k
    CROSS JOIN LATERAL (SELECT * FROM attestation WHERE claim=k.id AND claim<>witness OFFSET 0) a JOIN attestation r ON r.claim=a.witness AND r.witness=r.claim GROUP BY a.claim,a.witness,r.trust),
read_a AS MATERIALIZED (SELECT claim,trunk,games,tokens,score,position,trust FROM input,laplace_attested(ids) WHERE witness),
deltas AS (
SELECT 'entity' AS kind,
       (SELECT count(*) FROM base_e) AS stored,(SELECT count(*) FROM read_e) AS returned,
       (SELECT count(*) FROM (TABLE base_e EXCEPT ALL TABLE read_e) m) AS missing_or_changed,
       (SELECT count(*) FROM (TABLE read_e EXCEPT ALL TABLE base_e) e) AS extra_or_changed
UNION ALL
SELECT 'physicality' AS kind,
       (SELECT count(*) FROM base_p) AS stored,(SELECT count(*) FROM read_p) AS returned,
       (SELECT count(*) FROM (TABLE base_p EXCEPT ALL TABLE read_p) m) AS missing_or_changed,
       (SELECT count(*) FROM (TABLE read_p EXCEPT ALL TABLE base_p) e) AS extra_or_changed
UNION ALL
SELECT 'consensus' AS kind,
       (SELECT count(*) FROM base_c) AS stored,(SELECT count(*) FROM read_c) AS returned,
       (SELECT count(*) FROM (TABLE base_c EXCEPT ALL TABLE read_c) m) AS missing_or_changed,
       (SELECT count(*) FROM (TABLE read_c EXCEPT ALL TABLE base_c) e) AS extra_or_changed
UNION ALL
SELECT 'attestation' AS kind,
       (SELECT count(*) FROM base_a) AS stored,(SELECT count(*) FROM read_a) AS returned,
       (SELECT count(*) FROM (TABLE base_a EXCEPT ALL TABLE read_a) m) AS missing_or_changed,
       (SELECT count(*) FROM (TABLE read_a EXCEPT ALL TABLE base_a) e) AS extra_or_changed
)
SELECT *, stored > 0 AND missing_or_changed=0 AND extra_or_changed=0 AS ok
FROM deltas
;
COMMIT;
