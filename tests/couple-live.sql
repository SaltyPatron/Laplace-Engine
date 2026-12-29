\set ON_ERROR_STOP on
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SET LOCAL statement_timeout='8s';
SELECT current_database(),current_user,version();
SELECT * FROM laplace_scan_counters(true);
EXPLAIN (ANALYZE,BUFFERS,SETTINGS)
SELECT * FROM laplace_couple(ARRAY[laplace_text_id('dog')],4096,'{}',-1::smallint,0,0,
                            NULL,2,laplace_text_id('dog'),NULL,NULL,ARRAY[0]::smallint[],NULL);
SELECT * FROM laplace_scan_counters(true);

DO $$
DECLARE
    key blake3 := laplace_text_id('dog');
    elected blake3[];
    found bigint;
BEGIN
    SELECT array_agg(laplace_compose(vertices) ORDER BY occ,entity,vertices)
    INTO elected FROM laplace_couple(ARRAY[key,key],24,'{}',-1::smallint,0,0,
                                     NULL,2,key,NULL,NULL,ARRAY[0]::smallint[],NULL)
    WHERE route=0 AND via=key;
    IF coalesce(cardinality(elected),0)=0 THEN RAISE EXCEPTION 'No elected strands'; END IF;
    SELECT count(DISTINCT p.ordinal) INTO found
    FROM laplace_physicalities(elected,1::smallint,NULL) p
    JOIN laplace_standings_scoped(elected,NULL) s USING (ordinal)
    WHERE p.entity=elected[p.ordinal] AND laplace_mask256_has_all(p.mask,ARRAY[0]::smallint[])
      AND s.matches>0;
    IF found<>cardinality(elected) THEN RAISE EXCEPTION 'Elected strand evidence is incomplete'; END IF;
END $$;

-- Standard start and 1.Na3, produced by chess_positions. Compare the exact
-- aggregate under identical eligibility. No variant exclusions in either read.
\set parent ba7daa3d44d91cbb3405ebf4efe40294
\set child 21bf9158d77eb27e749ef886f9865bb2
SELECT * FROM laplace_scan_counters(true);
EXPLAIN (ANALYZE,BUFFERS,SETTINGS)
SELECT * FROM laplace_chess_continuation_curves(decode(:'parent','hex'),ARRAY[decode(:'child','hex')],200000,24,'{}');
SELECT * FROM laplace_scan_counters(true);
WITH comparison AS (
    SELECT * FROM laplace_chess_continuations(decode(:'parent','hex'),ARRAY[decode(:'child','hex')],200000)
), curves AS (
    SELECT * FROM laplace_chess_continuation_curves(decode(:'parent','hex'),ARRAY[decode(:'child','hex')],200000,24,'{}')
)
SELECT count(*)>0 AND bool_and(c.games=s.games AND c.rating=s.rating AND
       c.deviation=s.deviation AND c.confidence=s.confidence AND c.game_matches>0
       AND c.path IS NOT NULL AND c.trajectory IS NOT NULL) AS exact
FROM curves c JOIN comparison s USING (ordinal,child_pos) \gset
\if :exact
\else
    \echo 'Chess aggregate or elected trajectory mismatch'
    SELECT 1/0;
\endif
ROLLBACK;
