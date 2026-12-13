-- Run using psql -X -v ON_ERROR_STOP=1 against the populated substrate.
-- This is a full scan. A valid row shape does not establish semantic correctness.
BEGIN READ ONLY;
SET LOCAL max_parallel_workers_per_gather = 2;
SET LOCAL statement_timeout = '180s';
WITH registry AS MATERIALIZED (
    SELECT claim, trust FROM attestation WHERE claim = witness
)
SELECT count(*) AS testimony,
       (SELECT count(*) FROM registry) AS registrations,
       count(*) FILTER (WHERE r.claim IS NULL) AS unregistered,
       count(*) FILTER (WHERE a.score NOT BETWEEN 0 AND 1 OR a.tokens < a.games
                        OR a.games < 1 OR a.score IS NULL OR a.games IS NULL
                        OR a.tokens IS NULL) AS invalid,
       count(*) FILTER (WHERE a.score = 0) AS losses,
       count(*) FILTER (WHERE a.score > 0 AND a.score < 1) AS fractional,
       count(*) FILTER (WHERE a.games > 1) AS repeated
FROM attestation a LEFT JOIN registry r ON a.witness = r.claim
WHERE a.claim <> a.witness;
COMMIT;
