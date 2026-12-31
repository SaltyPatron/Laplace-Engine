/* Scoped multi-step comparative & superlative order closure over witnessed relations (#192).
 *
 * Extracts directed comparative edges (LHS >_scale RHS) from prompt clauses carrying an
 * attested comparative feature (firmware polar_evidence: [w, [Degree, Cmp]]), computes
 * transitive reachability with strict acyclicity verification, aligns the question's
 * attested superlative ([q, [Degree, Sup]]) against the premise scale via attested lemma
 * equality (unique maximum) or attested sense/direct antonymy (unique minimum), and
 * projects the unique extremum participant as a grounded P_BOUND proposal.
 *
 * Zero hardcoded words, languages, relation names, or prompt templates. Fails closed
 * (abstains) on cycles, missing premises, disconnected orders, or unrelated scales. */
#include "program_internal.h"
#include "program_endpoints.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

static int is_upos(const State *st, const lp_highway *hw, const lp_bank *upos, int occ, uint32_t slot){
    if (!upos || !upos->list || occ < 0 || occ >= st->nocc || !st->composed[occ]) return 0;
    const lp_tier0_record *rec = lp_highway_at(hw, upos->list, slot);
    return rec && lp_id_eq(&st->role_read[occ], &rec->id);
}

static int is_clause_sep(const State *st, const lp_highway *hw, const lp_bank *upos, int occ){
    if (occ < 0 || occ >= st->nocc) return 1;
    if (!st->composed[occ]) {
        /* Sentence/clause punctuation (comma, semicolon, period, question/exclamation)
         * is a non-composed Tier-0 token other than whitespace. */
        if (st->prompt_text && st->occ_len[occ] > 0 && st->occ_off[occ] + st->occ_len[occ] <= st->prompt_len) {
            uint8_t b0 = st->prompt_text[st->occ_off[occ]];
            if (b0 == ',' || b0 == ';' || b0 == '.' || b0 == '?' || b0 == '!') return 1;
        }
        return 0;
    }
    return is_upos(st, hw, upos, occ, LP_UPOS_SLOT_CCONJ) ||
           is_upos(st, hw, upos, occ, LP_UPOS_SLOT_PUNCT);
}

static int is_entity_occ(const State *st, const lp_highway *hw, const lp_bank *upos, int occ){
    if (occ < 0 || occ >= st->nocc || !st->composed[occ]) return 0;
    if (st->occ_interrogative && st->occ_interrogative[occ]) return 0;
    if (is_upos(st, hw, upos, occ, LP_UPOS_SLOT_AUX) ||
        is_upos(st, hw, upos, occ, LP_UPOS_SLOT_ADP) ||
        is_upos(st, hw, upos, occ, LP_UPOS_SLOT_SCONJ) ||
        is_upos(st, hw, upos, occ, LP_UPOS_SLOT_CCONJ) ||
        is_upos(st, hw, upos, occ, LP_UPOS_SLOT_DET) ||
        is_upos(st, hw, upos, occ, LP_UPOS_SLOT_PART) ||
        is_upos(st, hw, upos, occ, LP_UPOS_SLOT_PUNCT) ||
        is_upos(st, hw, upos, occ, LP_UPOS_SLOT_PRON))
        return 0;
    return 1;
}

static int is_gradable_occ(const State *st, const lp_highway *hw, const lp_bank *upos, int occ){
    if (occ < 0 || occ >= st->nocc || !st->composed[occ]) return 0;
    if (st->occ_interrogative && st->occ_interrogative[occ]) return 0;
    if (is_upos(st, hw, upos, occ, LP_UPOS_SLOT_ADJ) ||
        is_upos(st, hw, upos, occ, LP_UPOS_SLOT_ADV)) return 1;
    if (st->has_occ_mask && st->has_occ_mask[occ]) {
        return lp_mask_has(st->occ_mask[occ], upos, LP_UPOS_SLOT_ADJ) ||
               lp_mask_has(st->occ_mask[occ], upos, LP_UPOS_SLOT_ADV);
    }
    return 0;
}

/* Collect attested lemmas of `word` (falling back to `word` itself if it has no distinct lemma). */
static void collect_lemmas(State *st, lp_id word, lp_idmap *out, double *best_conf){
    lp_idmap_put(out, &word, NULL);
    if (!st->fw || st->fw->nsense_predicate <= 2 || !require_probes(st, 1)) return;
    lp_id rel = st->fw->id.sense_rel[2]; /* firmware-declared lemma relation */
    EndpointRows er = read_filtered_endpoints(st, &word, 1, &rel, 1);
    Ids pts = {0};
    for (int r = 0; r < er.n; r++) {
        if (!er.rows[r].claim || !er.rows[r].stood || !(er.rows[r].r.rating > LP_GLICKO_RATING)) continue;
        path_into(&pts, endpoint_path(&er.rows[r]));
        if (pts.n != 3 || !lp_id_eq(&pts.v[0], &word) || !lp_id_eq(&pts.v[1], &rel)) continue;
        double c = lp_confidence(&er.rows[r].r, st->fw->k);
        if (c > 0.0) {
            lp_idmap_put(out, &pts.v[2], NULL);
            if (best_conf && c > *best_conf) *best_conf = c;
        }
    }
    lp_vec_free(&pts);
    release_endpoint_rows(&er);
}

/* Check whether any lemma in `a` is attested as a negate_relation (antonym) of any lemma in `b`,
 * either directly or across attested lexical senses ([word, lexical_sense, sense]). */
static int lemmas_are_antonyms(State *st, const lp_idmap *a, const lp_idmap *b,
                               lp_id *claim_out, double *conf_out){
    const Firmware *fw = st->fw;
    if (!fw || fw->nnegate_relation <= 0) return 0;
    size_t na = lp_idmap_count(a), nb = lp_idmap_count(b);
    if (!na || !nb) return 0;

    /* 1. Direct surface/lemma antonym check: [lemma_a, neg_rel, lemma_b]. */
    if (require_probes(st, 1)) {
        EndpointRows dr = read_filtered_endpoints(st, lp_idmap_keys(a), (int)na,
            fw->id.negate_relation, fw->nnegate_relation);
        Ids pts = {0};
        for (int r = 0; r < dr.n; r++) {
            if (!dr.rows[r].claim || !dr.rows[r].stood || !(dr.rows[r].r.rating > LP_GLICKO_RATING)) continue;
            path_into(&pts, endpoint_path(&dr.rows[r]));
            if (pts.n != 3) continue;
            int hit = (lp_idmap_find(a, &pts.v[0]) >= 0 && lp_idmap_find(b, &pts.v[2]) >= 0) ||
                      (lp_idmap_find(b, &pts.v[0]) >= 0 && lp_idmap_find(a, &pts.v[2]) >= 0);
            if (!hit) continue;
            double c = lp_confidence(&dr.rows[r].r, fw->k);
            if (c > 0.0) {
                if (claim_out) *claim_out = dr.rows[r].entity;
                if (conf_out) *conf_out = c;
                lp_vec_free(&pts);
                release_endpoint_rows(&dr);
                return 1;
            }
        }
        lp_vec_free(&pts);
        release_endpoint_rows(&dr);
    }

    /* 2. Lexical-sense antonym check: [lemma, lexical_sense, sense] -> [sense_a, neg_rel, sense_b]. */
    if (!st->lexical.np || lp_id_eq(&st->lexical.sense, &(lp_id){{0}}) || !require_probes(st, 2))
        return 0;
    lp_id *both = lp_alloc((na + nb) * sizeof *both);
    memcpy(both, lp_idmap_keys(a), na * sizeof *both);
    memcpy(both + na, lp_idmap_keys(b), nb * sizeof *both);
    EndpointRows sr = read_filtered_endpoints(st, both, (int)(na + nb), &st->lexical.sense, 1);
    lp_free(both);

    lp_idmap *sa = lp_idmap_new(), *sb = lp_idmap_new();
    Ids pts = {0};
    for (int r = 0; r < sr.n; r++) {
        if (!sr.rows[r].claim || !sr.rows[r].stood || !(sr.rows[r].r.rating > LP_GLICKO_RATING)) continue;
        path_into(&pts, endpoint_path(&sr.rows[r]));
        if (pts.n != 3 || !lp_id_eq(&pts.v[1], &st->lexical.sense)) continue;
        if (lp_idmap_find(a, &pts.v[0]) >= 0) lp_idmap_put(sa, &pts.v[2], NULL);
        if (lp_idmap_find(b, &pts.v[0]) >= 0) lp_idmap_put(sb, &pts.v[2], NULL);
    }
    release_endpoint_rows(&sr);

    int found = 0;
    size_t nsa = lp_idmap_count(sa);
    if (nsa > 0 && lp_idmap_count(sb) > 0 && require_probes(st, 1)) {
        EndpointRows ar = read_filtered_endpoints(st, lp_idmap_keys(sa), (int)nsa,
            fw->id.negate_relation, fw->nnegate_relation);
        double best_c = 0.0;
        lp_id best_claim = {{0}};
        for (int r = 0; r < ar.n; r++) {
            if (!ar.rows[r].claim || !ar.rows[r].stood || !(ar.rows[r].r.rating > LP_GLICKO_RATING)) continue;
            path_into(&pts, endpoint_path(&ar.rows[r]));
            if (pts.n != 3) continue;
            int hit = (lp_idmap_find(sa, &pts.v[0]) >= 0 && lp_idmap_find(sb, &pts.v[2]) >= 0) ||
                      (lp_idmap_find(sb, &pts.v[0]) >= 0 && lp_idmap_find(sa, &pts.v[2]) >= 0);
            if (!hit) continue;
            double c = lp_confidence(&ar.rows[r].r, fw->k);
            if (c > best_c) {
                best_c = c;
                best_claim = ar.rows[r].entity;
                found = 1;
            }
        }
        if (found) {
            if (claim_out) *claim_out = best_claim;
            if (conf_out) *conf_out = best_c;
        }
        release_endpoint_rows(&ar);
    }
    lp_vec_free(&pts);
    lp_idmap_free(sa);
    lp_idmap_free(sb);
    return found;
}

FrameProjection lp_program_order(State *st, FILE *receipt_out){
    FrameProjection out = { .ordinal = -1 };
    const Firmware *fw = st ? st->fw : NULL;
    if (!st || !st->pg || !fw || !st->occ_interrogative || st->nocc < 5) return out;
    if (lp_id_eq(&fw->comparative_feature_id, &(lp_id){{0}}) ||
        lp_id_eq(&fw->superlative_feature_id, &(lp_id){{0}})) return out;

    const lp_highway *hw = lp_highway_map(NULL);
    const lp_bank *upos = hw ? lp_highway_bank(hw, "upos") : NULL;
    if (!upos) return out;

    /* Cheap zero-DB prefilter: need an interrogative and >= 2 gradable (ADJ/ADV) tokens. */
    int q_occ = -1;
    int grad_occ[64], ngrad = 0;
    for (int i = 0; i < st->nocc; i++) {
        if (!st->composed[i]) continue;
        if (st->occ_interrogative[i]) q_occ = i;
        else if (ngrad < 64 && is_gradable_occ(st, hw, upos, i)) grad_occ[ngrad++] = i;
    }
    if (q_occ < 0 || ngrad < 2 || !require_probes(st, 1)) return out;

    /* Single batched standings probe for [w, Degree=Cmp] and [w, Degree=Sup]. */
    lp_id *qids = lp_alloc((size_t)(ngrad * 2) * sizeof *qids);
    for (int k = 0; k < ngrad; k++) {
        lp_id p1[2] = { st->occ[grad_occ[k]], fw->comparative_feature_id };
        lp_id p2[2] = { st->occ[grad_occ[k]], fw->superlative_feature_id };
        lp_id_compose(p1, 2, &qids[2 * k]);
        lp_id_compose(p2, 2, &qids[2 * k + 1]);
    }
    lp_rating *rats = lp_alloc((size_t)(ngrad * 2) * sizeof *rats);
    uint8_t *has = lp_zalloc((size_t)(ngrad * 2));
    standings_of_ids(st->pg, qids, ngrad * 2,
                     st->witness_scope, st->nwitness_scope, st->witness_scoped,
                     rats, NULL, has);
    st->trips++; st->work.db_probes++;

    int cmp_list[32], ncmp = 0;
    double cmp_conf[32];
    int sup_occ = -1;
    double sup_conf = 0.0;
    lp_id sup_claim = {{0}};
    for (int k = 0; k < ngrad; k++) {
        int occ = grad_occ[k];
        if (has[2 * k] && rats[2 * k].rating > LP_GLICKO_RATING && occ < q_occ && ncmp < 32) {
            st->work.rows_scanned++;
            cmp_list[ncmp] = occ;
            cmp_conf[ncmp] = lp_confidence(&rats[2 * k], fw->k);
            ncmp++;
        }
        if (has[2 * k + 1] && rats[2 * k + 1].rating > LP_GLICKO_RATING && occ > q_occ) {
            st->work.rows_scanned++;
            double sc = lp_confidence(&rats[2 * k + 1], fw->k);
            if (sup_occ < 0 || sc > sup_conf) {
                sup_occ = occ;
                sup_conf = sc;
                sup_claim = qids[2 * k + 1];
            }
        }
    }
    lp_free(qids); lp_free(rats); lp_free(has);
    if (ncmp < 1 || sup_occ < 0) return out;

    /* Extract directed comparative arcs LHS > RHS from each comparative clause. */
    typedef struct { int lhs, rhs, cmp; double conf; } CmpEdge;
    CmpEdge edges[32];
    int nedges = 0;
    lp_id scale_word = {{0}};
    for (int k = 0; k < ncmp; k++) {
        int c = cmp_list[k];
        if (st->polarity[c] < 0) return out; /* negated comparative is non-strict */
        int lhs = -1, rhs = -1;
        for (int j = c - 1; j >= 0; j--) {
            if (is_clause_sep(st, hw, upos, j)) break;
            if (is_entity_occ(st, hw, upos, j)) { lhs = j; break; }
        }
        for (int j = c + 1; j < q_occ; j++) {
            if (is_clause_sep(st, hw, upos, j)) break;
            if (is_entity_occ(st, hw, upos, j)) { rhs = j; break; }
        }
        if (lhs < 0 || rhs < 0) return out; /* never silently drop an unbound comparative premise */
        if (lp_id_eq(&st->occ[lhs], &st->occ[rhs])) {
            out.active = 1;
            out.reason = "abstained: contradictory comparative premises";
            return out;
        }
        if (st->polarity[lhs] < 0 || st->polarity[rhs] < 0) return out;
        if (nedges == 0) scale_word = st->occ[c];
        else if (!lp_id_eq(&scale_word, &st->occ[c])) return out; /* mixed scales */
        edges[nedges++] = (CmpEdge){ lhs, rhs, c, cmp_conf[k] };
    }
    if (nedges < 1) return out;

    /* Verify scale alignment (same lemma => MAX, attested antonym => MIN). */
    lp_idmap *cmp_lemmas = lp_idmap_new(), *sup_lemmas = lp_idmap_new();
    double lconf_c = 0.0, lconf_s = 0.0;
    collect_lemmas(st, scale_word, cmp_lemmas, &lconf_c);
    collect_lemmas(st, st->occ[sup_occ], sup_lemmas, &lconf_s);

    int want_min = -1;
    double scale_conf = sup_conf;
    lp_id scale_claim = sup_claim;
    for (size_t i = 0; i < lp_idmap_count(cmp_lemmas); i++) {
        if (lp_idmap_find(sup_lemmas, lp_idmap_key(cmp_lemmas, i)) >= 0) {
            want_min = 0; /* same lemma -> unique maximum */
            if (lconf_c > 0.0 && (scale_conf <= 0.0 || lconf_c < scale_conf)) scale_conf = lconf_c;
            if (lconf_s > 0.0 && (scale_conf <= 0.0 || lconf_s < scale_conf)) scale_conf = lconf_s;
            break;
        }
    }
    if (want_min < 0) {
        lp_id ant_claim = {{0}};
        double ant_conf = 0.0;
        if (lemmas_are_antonyms(st, cmp_lemmas, sup_lemmas, &ant_claim, &ant_conf)) {
            want_min = 1; /* attested antonym -> unique minimum */
            scale_claim = ant_claim;
            if (ant_conf > 0.0 && (scale_conf <= 0.0 || ant_conf < scale_conf)) scale_conf = ant_conf;
        }
    }
    lp_idmap_free(cmp_lemmas);
    lp_idmap_free(sup_lemmas);
    if (want_min < 0) return out; /* unrelated scale: do not guess */

    /* Build participant graph and compute transitive closure (Floyd-Warshall, N <= 64). */
    lp_id nodes[64];
    int node_occ[64];
    int nn = 0;
    uint8_t reach[64][64];
    memset(reach, 0, sizeof reach);
    double min_edge_conf = scale_conf;
    for (int e = 0; e < nedges; e++) {
        int u = -1, v = -1;
        for (int i = 0; i < nn; i++) {
            if (lp_id_eq(&nodes[i], &st->occ[edges[e].lhs])) u = i;
            if (lp_id_eq(&nodes[i], &st->occ[edges[e].rhs])) v = i;
        }
        if (u < 0 && nn < 64) { u = nn; nodes[nn] = st->occ[edges[e].lhs]; node_occ[nn] = edges[e].lhs; nn++; }
        if (v < 0 && nn < 64) { v = nn; nodes[nn] = st->occ[edges[e].rhs]; node_occ[nn] = edges[e].rhs; nn++; }
        if (u < 0 || v < 0) return out;
        reach[u][v] = 1;
        if (edges[e].conf > 0.0 && (min_edge_conf <= 0.0 || edges[e].conf < min_edge_conf)) min_edge_conf = edges[e].conf;
    }
    if (nn < 2) return out;

    for (int k = 0; k < nn; k++)
        for (int i = 0; i < nn; i++) if (reach[i][k])
            for (int j = 0; j < nn; j++) if (reach[k][j])
                reach[i][j] = 1;

    /* Fail closed on any cycle (contradictory premises). */
    for (int i = 0; i < nn; i++) {
        if (reach[i][i]) {
            out.active = 1;
            out.reason = "abstained: contradictory comparative premises";
            return out;
        }
    }

    /* Require a unique global extremum (dominates or is dominated by every other participant). */
    int winner = -1, nwin = 0;
    for (int i = 0; i < nn; i++) {
        int ok = 1;
        for (int j = 0; j < nn && ok; j++) {
            if (i == j) continue;
            if (want_min ? !reach[j][i] : !reach[i][j]) ok = 0;
        }
        if (ok) { winner = i; nwin++; }
    }
    if (nwin != 1 || winner < 0) {
        out.active = 1;
        out.reason = "abstained: comparative premises do not uniquely determine the requested extremum";
        return out;
    }

    if (receipt_out) {
        char wid[33], cid[33];
        lp_id_hex(&nodes[winner], wid);
        lp_id_hex(&scale_claim, cid);
        fprintf(receipt_out,
                "{\"event\":\"order_closure\",\"participants\":%d,\"edges\":%d,"
                "\"direction\":\"%s\",\"winner\":\"%s\",\"scale_claim\":\"%s\",\"confidence\":%.6g}\n",
                nn, nedges, want_min ? "min" : "max", wid, cid, min_edge_conf);
    }

    out.active = 1;
    out.ordinal = -1;
    out.prior_stored = 1;
    out.attested_surface = 1;
    out.proposal = (Prop){
        .id = nodes[winner],
        .kind = P_BOUND,
        .occ = node_occ[winner],
        .shape = INFINITY,
        .path_cost = INFINITY,
        .conf = min_edge_conf,
        .force = min_edge_conf,
        .chain_claim = scale_claim,
    };
    bit_union(st->pool, &out.proposal.by[CH_STRAND], &st->open);
    out.proposal.grounds = lp_owed(st, &out.proposal.by[CH_STRAND], &st->open);
    return out;
}
