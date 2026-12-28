/* Terminal trust follows the selected proof. Navigation may have a better
 * standing on another claim. Hop and branching costs only rank paths. */
#include "program_evidence.h"

static int local_trust(const State *st, const Cell *x, lp_id proof, double *trust){
    if (missing(proof)) { *trust = 0.0; return 1; }
    if (lp_ordered_evidence(x, proof)) { *trust = x->evidence_conf; return 1; }
    if (x && x->has_r && eq(proof, x->claim_id)) {
        *trust = lp_confidence(&x->r, st->fw->k);
        return 1;
    }
    const double *cached = st->terminal_confidence ?
        lp_idmap_lookup(st->terminal_confidence, &proof) : NULL;
    if (!cached) return 0;
    *trust = *cached;
    return 1;
}

double lp_terminal_trust(const State *st, const Cell *x, lp_id proof){
    double trust;
    return local_trust(st, x, proof, &trust) ? trust : 0.0;
}

int lp_terminal_admitted(const State *st, const Cell *x, lp_id proof){
    if (!st->pg || !(st->fw->confidence_floor > 0.0)) return 1;
    return lp_terminal_trust(st, x, proof) >= st->fw->confidence_floor;
}

static void collect_terminal(const State *st, const Cell *x, lp_id proof, lp_idmap *ids){
    double trust;
    if (!local_trust(st, x, proof, &trust)) lp_idmap_put(ids, &proof, NULL);
}

/* Resolve distinct uncached claims in one set per transport window.
 * Cache a missing standing too, but never cache an unfinished batch. */
static int resolve_set(State *st, lp_idmap *ids){
    const size_t count = lp_idmap_count(ids);
    const lp_id *keys = lp_idmap_keys(ids);
    if (count && !st->terminal_confidence)
        st->terminal_confidence = lp_idmap_sized(sizeof(double));
    size_t at = 0;
    while (at < count && require_probes(st, 1)) {
        size_t len = count - at;
        if (len > DB_ID_WINDOW) len = DB_ID_WINDOW;
        lp_rating *ratings = lp_zalloc(len * sizeof *ratings);
        uint8_t *has = lp_zalloc(len);
        standings_of_ids(st->pg, keys + at, (int)len, st->witness_scope,
                         st->nwitness_scope, st->witness_scoped, ratings, NULL, has);
        st->work.db_probes++;
        st->trips++;
        for (size_t i = 0; i < len; i++) {
            st->work.rows_scanned += has[i] != 0;
            double *value = lp_idmap_get(st->terminal_confidence, &keys[at+i], NULL);
            *value = has[i] ? lp_confidence(&ratings[i], st->fw->k) : 0.0;
        }
        lp_free(has);
        lp_free(ratings);
        at += len;
    }
    lp_idmap_free(ids);
    return at == count;
}

int lp_terminal_field(State *st, const Field *fd, const Bits *anchors){
    if (!st->pg || !(st->fw->confidence_floor > 0.0)) return 1;
    lp_idmap *ids = lp_idmap_new();
    for (int i = 0; i < fd->n; i++) {
        const Cell *x = &fd->c[i];
        if (x->has_r && !x->lateral_hop && x->evidence_conf > 0.0 &&
            bit_count_and(&x->direct_support, anchors) &&
            bit_count_and(&x->evidence_support, anchors))
            collect_terminal(st, x, x->evidence, ids);
    }
    return resolve_set(st, ids);
}

static lp_id proof_of(const Prop *p, const Cell *x){
    return missing(p->chain_claim) && x ? x->evidence : p->chain_claim;
}

int lp_terminal_proposals(State *st, const Field *fd, Prop *pp, int n){
    if (!st->pg || !(st->fw->confidence_floor > 0.0) || !n) return n;
    lp_idmap *ids = lp_idmap_new();
    for (int i = 0; i < n; i++) {
        if (pp[i].kind != P_CHAIN) continue;
        const Cell *x = fd->m ? cell_find(fd, &pp[i].id) : NULL;
        collect_terminal(st, x, proof_of(&pp[i], x), ids);
    }
    if (!resolve_set(st, ids)) return 0;
    int kept = 0;
    for (int i = 0; i < n; i++) {
        if (pp[i].kind == P_CHAIN) {
            const Cell *x = fd->m ? cell_find(fd, &pp[i].id) : NULL;
            if (!lp_terminal_admitted(st, x, proof_of(&pp[i], x))) continue;
        }
        pp[kept++] = pp[i];
    }
    return kept;
}
