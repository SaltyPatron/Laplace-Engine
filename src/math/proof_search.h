/* Formal proof-state trajectory search sharing LpTrajField, tier0.math, GIN containment,
 * 4D GiST KNN4D nomination, and Glicko-2 consensus with chess_search.c.
 * Zero heuristics; fail-closed on empty witness scope; explicit abstention when ungrounded. */
#ifndef LAPLACE_PROOF_SEARCH_H
#define LAPLACE_PROOF_SEARCH_H

#include "reader.h"
#include "laplace/laplace.h"
#include <stddef.h>
#include <stdint.h>

enum {
    LP_PROOF_MAX_HITS = 24,
    LP_PROOF_MAX_WITNESSES = 64
};

typedef struct {
    lp_id   declaration_id;
    lp_id   claim_id;        /* witnessed triple that matched the query */
    lp_id   match_id;        /* matched endpoint, possibly enclosing the ordered span */
    lp_id   signature_id;
    lp_id   proof_id;
    lp_id   name_id;
    char    name[128];
    char    signature[256];
    char    proof_preview[384];
    char    author[128];
    double  rating;
    double  deviation;
    double  confidence;
    double  score;
    double  frechet_dist;
    int64_t matches;
    int     proof_steps;
    int     from_knn;
    int     span_match;
    int     crosswalk_match;
} LpProofHit;

typedef struct {
    lp_id      query_id;
    int        abstained;
    char       reason[160];
    char       source[64];
    int        nhits;
    LpProofHit hits[LP_PROOF_MAX_HITS];
    int        traj_curves;
    int        knn_hits;
    int        exact_hits;
    int        math_crosswalks;
    uint64_t   db_probes;
    uint64_t   wall_us;
} LpProofResult;

/* Pure-substrate formal proof-state trajectory search across Lean 4 (mathlib4), Metamath,
 * OpenMath, and Wikidata Math witnesses. Fail-closed when scoped && nwitnesses <= 0.
 * Returns 0 on success (including honest abstention), 1 on lookup failure, 2 on invalid arguments. */
int lp_proof_search(PGconn *pg, const char *goal,
                    const lp_id *witnesses, int nwitnesses, int scoped,
                    int limit, LpProofResult *out);

/* Emit an LpProofResult as canonical JSON into out_buf (used by CLI and Laplace-MCP). */
void lp_proof_result_json(const LpProofResult *res, lp_buf *out_buf);

/* CLI command: laplace proof [-d conninfo] [--witness-ids ID,...] [--limit N] [--json] GOAL... */
int cmd_proof(int argc, char **argv);

#endif
