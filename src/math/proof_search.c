/* Pure-substrate formal proof-state trajectory search (Lean 4 / Metamath / OpenMath / Wikidata Math).
 * Shares LpTrajField, tier0.math perfcache, GIN holds/claims, 4D GiST KNN4D nomination, and
 * Glicko-2 witness standing with chess_search.c. */
#include "proof_search.h"
#include "math_cache.h"
#include "traj_field.h"
#include "laplace/json.h"
#include "laplace/tier0.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    PROOF_MAX_ANCHORS = 24,
    PROOF_MAX_QSEG    = 16,
    PROOF_MAX_CANDS   = 96
};

typedef struct {
    lp_id  ids[PROOF_MAX_QSEG];
    double pts[PROOF_MAX_QSEG * 4];
    int    n;
    lp_id  anchors[PROOF_MAX_ANCHORS];
    int    n_anchors;
    int    crosswalks;
} QueryDecomp;

static int is_ascii_space_or_delim(const char *s, size_t n){
    if (!s || n == 0) return 1;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c > 0x20 && c != '(' && c != ')' && c != '[' && c != ']' &&
            c != '{' && c != '}' && c != ',' && c != ';' && c != ':' && c != '$')
            return 0;
    }
    return 1;
}

static void add_unique_anchor(QueryDecomp *qd, const lp_id *id){
    if (!qd || !id || qd->n_anchors >= PROOF_MAX_ANCHORS) return;
    for (int i = 0; i < qd->n_anchors; i++) {
        if (lp_id_eq(&qd->anchors[i], id)) return;
    }
    qd->anchors[qd->n_anchors++] = *id;
}

typedef struct {
    QueryDecomp *qd;
    const char  *src;
    int          have_mc;
} SegSink;

static void on_query_segment(void *sink, size_t offset, size_t length, const lp_ref *val){
    SegSink *ss = (SegSink *)sink;
    if (!ss || !val || length == 0) return;
    const char *seg = ss->src + offset;
    if (is_ascii_space_or_delim(seg, length)) return;

    if (ss->qd->n < PROOF_MAX_QSEG) {
        int idx = ss->qd->n++;
        ss->qd->ids[idx] = val->id;
        lp_coord_xyzm(&val->c, ss->qd->pts + (size_t)idx * 4u);
    }
    add_unique_anchor(ss->qd, &val->id);

    /* Expand LaTeX <-> Unicode <-> OpenMath mathematical handles via tier0.math (0 DB trips). */
    if (ss->have_mc) {
        lp_id mapped;
        if (math_cache_latex_to_unicode(&val->id, &mapped)) {
            add_unique_anchor(ss->qd, &mapped);
            ss->qd->crosswalks++;
        }
        if (math_cache_unicode_to_latex(&val->id, &mapped)) {
            add_unique_anchor(ss->qd, &mapped);
            ss->qd->crosswalks++;
        }
        if (math_cache_notation_to_openmath(&val->id, &mapped)) {
            add_unique_anchor(ss->qd, &mapped);
            ss->qd->crosswalks++;
        }
        if (math_cache_openmath_to_notation(&val->id, &mapped)) {
            add_unique_anchor(ss->qd, &mapped);
            ss->qd->crosswalks++;
        }
    }
}

typedef struct {
    lp_id   decl_id;
    lp_id   sig_id;
    lp_id   proof_id;
    lp_id   name_id;
    lp_id   author_id;
    lp_id   steps[LP_TRAJ_MAX_LEN];
    int     nsteps;
    int     has_sig;
    int     has_proof;
    int     has_name;
    int     has_author;
    int     from_knn;
    double  anchor_dist;
    int     anchor_hits;
    double  rating;
    double  deviation;
    int64_t matches;
    int     curve_idx;
} ProofCand;

static ProofCand *cand_get(lp_idmap *cmap, const lp_id *decl_id, int from_knn, double dist){
    bool fresh = false;
    ProofCand *c = (ProofCand *)lp_idmap_get(cmap, decl_id, &fresh);
    if (!c) return NULL;
    if (fresh) {
        memset(c, 0, sizeof *c);
        c->decl_id = *decl_id;
        c->from_knn = from_knn;
        c->anchor_dist = dist;
        c->rating = LP_GLICKO_RATING;
        c->deviation = LP_GLICKO_DEVIATION;
        c->curve_idx = -1;
    } else {
        if (!from_knn) { c->from_knn = 0; c->anchor_dist = 0.0; }
        else if (dist < c->anchor_dist) c->anchor_dist = dist;
    }
    return c;
}

typedef struct {
    lp_id   subj, rel, obj;
    double  rating, deviation;
    int64_t matches;
    int     src_idx;
} ProofClaimRow;

static void probe_proof_claims(
    PGconn *pg, const lp_id *keys, int nkeys, const lp_id *preds, int npreds,
    int64_t fan, const lp_id *witnesses, int nwitnesses, int scoped,
    ProofClaimRow **out_rows, int *out_n, uint64_t *db_probes)
{
    *out_rows = NULL; *out_n = 0;
    if (!pg || !keys || nkeys <= 0 || !preds || npreds <= 0) return;
    if (scoped && (!witnesses || nwitnesses <= 0)) return;
    int16_t claim_bit = 0;
    Args a = { 0 };
    arg_ids(&a, keys, (size_t)nkeys);
    arg_i64(&a, fan);
    arg_i16_array(&a, &claim_bit, 1);
    arg_ids(&a, NULL, 0);
    arg_i16(&a, 0);                        /* endpoint = 0 (subject or object) */
    arg_ids(&a, preds, (size_t)npreds);    /* middle_any = formal proof predicates */
    arg_i64(&a, 3);                        /* arity = 3 (S, P, O triples) */
    arg_null(&a);                          /* opposite = NULL */
    if (scoped) arg_ids(&a, witnesses, (size_t)nwitnesses);
    else arg_null(&a);

    PGresult *q = db_call_try(pg, LP_SQL_CLAIMS_EACH_SCOPED, &a, NULL, 0);
    args_free(&a);
    if (db_probes) (*db_probes)++;
    if (!q) return;

    int nr = PQntuples(q);
    if (nr > 0) {
        ProofClaimRow *rows = malloc(sizeof(ProofClaimRow) * (size_t)nr);
        int w = 0;
        if (rows) {
            for (int r = 0; r < nr; r++) {
                lp_path p = col_path(q, r, 2);
                lp_claim_parts cp;
                if (!lp_claim_decode(p, &cp) || !cp.has_relation) continue;
                int64_t ord = col_i64(q, r, 0);
                double rat = PQgetisnull(q, r, 3) ? LP_GLICKO_RATING : col_f64(q, r, 3);
                double dev = PQgetisnull(q, r, 4) ? LP_GLICKO_DEVIATION : col_f64(q, r, 4);
                int64_t m  = PQgetisnull(q, r, 6) ? 1 : col_i64(q, r, 6);
                rows[w++] = (ProofClaimRow){
                    .subj = cp.subj, .rel = cp.rel, .obj = cp.obj,
                    .rating = rat, .deviation = dev, .matches = m,
                    .src_idx = (ord >= 1 && ord <= nkeys) ? (int)(ord - 1) : 0
                };
            }
            *out_rows = rows;
            *out_n = w;
        }
    }
    PQclear(q);
}

static void record_standing_vals(ProofCand *c, double rating, double deviation, int64_t matches){
    if (!c) return;
    if (matches > c->matches || (matches == c->matches && rating > c->rating)) {
        c->rating = rating;
        c->deviation = deviation;
        c->matches = matches;
    }
}

static void expand_latex_commands(lp_text *tx, const char *goal, QueryDecomp *qd, int have_mc){
    if (!tx || !goal || !qd || !have_mc) return;
    for (const char *p = goal; *p; p++) {
        if (*p != '\\') continue;
        const char *q = p + 1;
        while ((*q >= 'a' && *q <= 'z') || (*q >= 'A' && *q <= 'Z')) q++;
        size_t len = (size_t)(q - p);
        if (len < 2 || len >= 64) continue;
        lp_id cid;
        lp_text_id(tx, p, len, &cid);
        add_unique_anchor(qd, &cid);
        lp_id mapped;
        if (math_cache_latex_to_unicode(&cid, &mapped)) {
            add_unique_anchor(qd, &mapped);
            qd->crosswalks++;
        }
        if (math_cache_notation_to_openmath(&cid, &mapped)) {
            add_unique_anchor(qd, &mapped);
            qd->crosswalks++;
        }
        p = q - 1;
    }
}

static int cmp_proof_hit(const void *a, const void *b){
    const LpProofHit *x = (const LpProofHit *)a, *y = (const LpProofHit *)b;
    if (x->score != y->score) return (x->score > y->score) ? -1 : 1;
    if (x->matches != y->matches) return (x->matches > y->matches) ? -1 : 1;
    return lp_id_cmp(&x->declaration_id, &y->declaration_id);
}

static void copy_trimmed(char *dst, size_t cap, const char *src){
    if (!dst || cap == 0) return;
    dst[0] = 0;
    if (!src) return;
    while (*src == ' ' || *src == '\t' || *src == '\r' || *src == '\n') src++;
    size_t w = 0;
    int prev_ws = 0;
    for (const char *p = src; *p && w + 1 < cap; p++) {
        char ch = *p;
        if (ch == '\r' || ch == '\n' || ch == '\t') ch = ' ';
        if (ch == ' ') {
            if (prev_ws) continue;
            prev_ws = 1;
        } else {
            prev_ws = 0;
        }
        dst[w++] = ch;
    }
    while (w > 0 && dst[w - 1] == ' ') w--;
    dst[w] = 0;
}

int lp_proof_search(PGconn *pg, const char *goal,
                    const lp_id *witnesses, int nwitnesses, int scoped,
                    int limit, LpProofResult *out){
    if (!out) return 2;
    memset(out, 0, sizeof *out);
    uint64_t t0_ns = os_monotonic_ns();

    if (!goal || !*goal) {
        out->abstained = 1;
        snprintf(out->source, sizeof out->source, "abstained");
        snprintf(out->reason, sizeof out->reason, "empty proof goal");
        return 2;
    }
    if (!pg) {
        out->abstained = 1;
        snprintf(out->source, sizeof out->source, "abstained");
        snprintf(out->reason, sizeof out->reason, "database connection unavailable");
        return 0;
    }
    if (scoped && (!witnesses || nwitnesses <= 0)) {
        out->abstained = 1;
        snprintf(out->source, sizeof out->source, "abstained");
        snprintf(out->reason, sizeof out->reason, "empty witness scope");
        out->wall_us = (os_monotonic_ns() - t0_ns) / 1000u;
        return 0;
    }
    if (limit <= 0) limit = 8;
    if (limit > LP_PROOF_MAX_HITS) limit = LP_PROOF_MAX_HITS;

    const lp_tier0_record *t0_rom = lp_tier0_map(NULL);
    if (!t0_rom) {
        out->abstained = 1;
        snprintf(out->source, sizeof out->source, "abstained");
        snprintf(out->reason, sizeof out->reason, "tier0.bin unavailable");
        return 0;
    }

    lp_text *tx = lp_text_new(t0_rom);
    if (!tx) {
        out->abstained = 1;
        snprintf(out->source, sizeof out->source, "abstained");
        snprintf(out->reason, sizeof out->reason, "failed to allocate text context");
        return 0;
    }

    /* 1. Client-side UAX #29 + tier0.math decomposition (0 DB trips). */
    QueryDecomp qd;
    memset(&qd, 0, sizeof qd);
    int have_mc = (math_cache_map() != NULL);
    SegSink sink = { &qd, goal, have_mc };
    lp_ref qref = lp_text_segments(tx, (const uint8_t *)goal, strlen(goal), on_query_segment, &sink);
    expand_latex_commands(tx, goal, &qd, have_mc);
    out->query_id = qref.id;
    out->math_crosswalks = qd.crosswalks;

    /* Ensure exact full-goal ID is also an anchor (for literal theorem/signature lookup). */
    add_unique_anchor(&qd, &qref.id);
    if (qd.n == 0) {
        qd.ids[0] = qref.id;
        lp_coord_xyzm(&qref.c, qd.pts);
        qd.n = 1;
    }

    /* Canonical formal proof predicates across Lean 4 (Mathlib4/ERH), Metamath, OpenMath & Wikidata Math. */
    lp_id p_decl_sig, p_impl_by, p_decl_id, p_formal_stmt, p_proof_uses, p_hyp, p_def_form, p_formula, p_author;
    lp_text_id(tx, "declaration signature", 21, &p_decl_sig);
    lp_text_id(tx, "implemented by",        14, &p_impl_by);
    lp_text_id(tx, "declared identifier",   19, &p_decl_id);
    lp_text_id(tx, "formal statement",      16, &p_formal_stmt);
    lp_text_id(tx, "proof uses",            10, &p_proof_uses);
    lp_text_id(tx, "hypothesis",            10, &p_hyp);
    lp_text_id(tx, "defining formula",      16, &p_def_form);
    lp_text_id(tx, "formula",                7, &p_formula);
    lp_text_id(tx, "author",                 6, &p_author);
    lp_text_free(tx);

    lp_id proof_preds[8] = {
        p_decl_sig, p_impl_by, p_decl_id, p_formal_stmt,
        p_proof_uses, p_hyp, p_def_form, p_formula
    };
    lp_id hydrate_preds[8] = {
        p_decl_sig, p_impl_by, p_decl_id, p_formal_stmt,
        p_proof_uses, p_def_form, p_formula, p_author
    };

    /* 2. Rank query anchors by continuous substrate salience (info_bits from GIN posting counts). */
    lp_id ranked_anchors[PROOF_MAX_ANCHORS];
    int n_ranked = 0;
    if (qd.n_anchors > 0) {
        int nsal = 0;
        LpSalienceRow *sal = salience_df_of(pg, qd.anchors, qd.n_anchors, &nsal);
        out->db_probes++;
        if (sal && nsal > 0) {
            /* Sort indices by descending info_bits (excluding absent df==0 unless exact query_id). */
            int order[PROOF_MAX_ANCHORS];
            double bits[PROOF_MAX_ANCHORS];
            int cnt = 0;
            for (int i = 0; i < nsal && cnt < PROOF_MAX_ANCHORS; i++) {
                if (sal[i].df <= 0) continue;
                order[cnt] = i;
                bits[cnt] = sal[i].info_bits;
                cnt++;
            }
            for (int i = 1; i < cnt; i++) {
                int oi = order[i]; double bi = bits[i]; int j = i - 1;
                while (j >= 0 && bits[j] < bi) { order[j + 1] = order[j]; bits[j + 1] = bits[j]; j--; }
                order[j + 1] = oi; bits[j + 1] = bi;
            }
            for (int i = 0; i < cnt && n_ranked < 8; i++) {
                ranked_anchors[n_ranked++] = sal[order[i]].id;
            }
            free(sal);
        } else {
            free(sal);
            for (int i = 0; i < qd.n_anchors && n_ranked < 8; i++)
                ranked_anchors[n_ranked++] = qd.anchors[i];
        }
    }

    lp_idmap *cmap = lp_idmap_sized(sizeof(ProofCand));
    LpTrajField *tf = lp_traj_field_new();

    /* 3. Probe 1 — Exact GIN proof-claim & container trajectory discovery on top salient anchors. */
    if (n_ranked > 0 && cmap && tf) {
        /* 3a. Direct formal proof claims mentioning any top anchor across all 8 proof predicates in 1 scan. */
        ProofClaimRow *rh = NULL;
        int nrel = 0;
        probe_proof_claims(pg, ranked_anchors, n_ranked, proof_preds, 8, 24,
                           witnesses, nwitnesses, scoped, &rh, &nrel, &out->db_probes);
        for (int i = 0; i < nrel; i++) {
            lp_id subj = rh[i].subj, pred = rh[i].rel, obj = rh[i].obj;
            if (lp_idmap_count(cmap) >= PROOF_MAX_CANDS && lp_idmap_find(cmap, &subj) < 0) continue;
            ProofCand *c = cand_get(cmap, &subj, 0, 0.0);
            if (!c) continue;
            c->anchor_hits++;
            record_standing_vals(c, rh[i].rating, rh[i].deviation, rh[i].matches);
            if ((lp_id_eq(&pred, &p_decl_sig) || lp_id_eq(&pred, &p_formal_stmt) ||
                 lp_id_eq(&pred, &p_def_form) || lp_id_eq(&pred, &p_formula)) && !c->has_sig) {
                c->sig_id = obj; c->has_sig = 1;
            } else if (lp_id_eq(&pred, &p_impl_by) && !c->has_proof) {
                c->proof_id = obj; c->has_proof = 1;
            } else if (lp_id_eq(&pred, &p_decl_id) && !c->has_name) {
                c->name_id = obj; c->has_name = 1;
            } else if (lp_id_eq(&pred, &p_proof_uses) && c->nsteps < LP_TRAJ_MAX_LEN - 1) {
                c->steps[c->nsteps++] = obj;
            }
        }
        free(rh);

        /* 3b. Step 1 level up from anchor occurrences into enclosing signatures/statements -> proof claims. */
        if ((int)lp_idmap_count(cmap) < limit * 2) {
            int ntop = n_ranked < 4 ? n_ranked : 4;
            int ncont = 0;
            int chub[16]; memset(chub, 0, sizeof chub);
            Hold *ch = holds_capped_scoped(pg, ranked_anchors, ntop, 48, 0, 2,
                                           witnesses, nwitnesses, scoped, chub, &ncont);
            out->db_probes++;
            if (ch && ncont > 0) {
                lp_id containers[64];
                int nc = 0;
                for (int i = 0; i < ncont && nc < 64; i++) {
                    int dup = 0;
                    for (int j = 0; j < nc; j++) if (lp_id_eq(&containers[j], &ch[i].entity)) { dup = 1; break; }
                    if (!dup) containers[nc++] = ch[i].entity;
                }
                if (nc > 0) {
                    ProofClaimRow *rh2 = NULL;
                    int nrel2 = 0;
                    probe_proof_claims(pg, containers, nc, proof_preds, 8, 8,
                                       witnesses, nwitnesses, scoped, &rh2, &nrel2, &out->db_probes);
                    for (int i = 0; i < nrel2; i++) {
                        lp_id subj = rh2[i].subj, pred = rh2[i].rel, obj = rh2[i].obj;
                        if (lp_idmap_count(cmap) >= PROOF_MAX_CANDS && lp_idmap_find(cmap, &subj) < 0) continue;
                        ProofCand *c = cand_get(cmap, &subj, 0, 0.0);
                        if (!c) continue;
                        c->anchor_hits++;
                        record_standing_vals(c, rh2[i].rating, rh2[i].deviation, rh2[i].matches);
                        if ((lp_id_eq(&pred, &p_decl_sig) || lp_id_eq(&pred, &p_formal_stmt) ||
                             lp_id_eq(&pred, &p_def_form) || lp_id_eq(&pred, &p_formula)) && !c->has_sig) {
                            c->sig_id = obj; c->has_sig = 1;
                        } else if (lp_id_eq(&pred, &p_impl_by) && !c->has_proof) {
                            c->proof_id = obj; c->has_proof = 1;
                        } else if (lp_id_eq(&pred, &p_decl_id) && !c->has_name) {
                            c->name_id = obj; c->has_name = 1;
                        }
                    }
                    free(rh2);
                }
            }
            holds_free(ch, ncont);
        }
    }

    /* 4. Probe 2 — Out-of-book / sparse 4D GiST KNN4D nomination (mirroring chess_search.c). */
    if (cmap && tf && (int)lp_idmap_count(cmap) < limit) {
        uint8_t ewkb[64];
        size_t ewkb_len = lp_ewkb_coord(&qref.c, ewkb, sizeof ewkb);
        if (ewkb_len > 0) {
            Args ka = { 0 };
            arg_raw(&ka, ewkb, ewkb_len);
            arg_i32(&ka, 24);
            arg_bool(&ka, 0);          /* 4D Euclidean distance in B^4 */
            arg_i16(&ka, 1);           /* min_tier = 1 (skip Tier-0 codepoints) */
            PGresult *kq = db_call_try(pg, LP_SQL_KNN4D, &ka, NULL, 0);
            args_free(&ka);
            out->db_probes++;
            if (kq) {
                int nk = PQntuples(kq);
                lp_id knn_ids[24];
                double knn_dist[24];
                int nuse = 0;
                for (int r = 0; r < nk && nuse < 24; r++) {
                    knn_ids[nuse] = *col_id(kq, r, 1);
                    double d = col_f64(kq, r, 4);
                    knn_dist[nuse] = (isfinite(d) && d >= 0.0) ? d : 1.0;
                    nuse++;
                }
                PQclear(kq);
                if (nuse > 0) {
                    ProofClaimRow *kh = NULL;
                    int nkh = 0;
                    probe_proof_claims(pg, knn_ids, nuse, proof_preds, 8, 8,
                                       witnesses, nwitnesses, scoped, &kh, &nkh, &out->db_probes);
                    for (int i = 0; i < nkh; i++) {
                        lp_id subj = kh[i].subj, pred = kh[i].rel, obj = kh[i].obj;
                        if (lp_idmap_count(cmap) >= PROOF_MAX_CANDS && lp_idmap_find(cmap, &subj) < 0) continue;
                        double d = (kh[i].src_idx >= 0 && kh[i].src_idx < nuse) ? knn_dist[kh[i].src_idx] : 1.0;
                        ProofCand *c = cand_get(cmap, &subj, 1, d);
                        if (!c) continue;
                        record_standing_vals(c, kh[i].rating, kh[i].deviation, kh[i].matches);
                        if ((lp_id_eq(&pred, &p_decl_sig) || lp_id_eq(&pred, &p_formal_stmt) ||
                             lp_id_eq(&pred, &p_def_form) || lp_id_eq(&pred, &p_formula)) && !c->has_sig) {
                            c->sig_id = obj; c->has_sig = 1;
                        } else if (lp_id_eq(&pred, &p_impl_by) && !c->has_proof) {
                            c->proof_id = obj; c->has_proof = 1;
                        } else if (lp_id_eq(&pred, &p_decl_id) && !c->has_name) {
                            c->name_id = obj; c->has_name = 1;
                        }
                    }
                    free(kh);
                }
            }
        }
    }

    /* 5. Probe 3 — Batched hydration of nominated theorem declarations (signature, proof body, name, author, steps). */
    size_t ncands = cmap ? lp_idmap_count(cmap) : 0;
    if (ncands > 0 && tf) {
        size_t nhyd = ncands < 48u ? ncands : 48u;
        lp_id hyd_ids[48];
        for (size_t i = 0; i < nhyd; i++) hyd_ids[i] = *lp_idmap_key(cmap, i);

        ProofClaimRow *hh = NULL;
        int nh = 0;
        probe_proof_claims(pg, hyd_ids, (int)nhyd, hydrate_preds, 8, 16,
                           witnesses, nwitnesses, scoped, &hh, &nh, &out->db_probes);
        for (int i = 0; i < nh; i++) {
            lp_id subj = hh[i].subj, pred = hh[i].rel, obj = hh[i].obj;
            ProofCand *c = (ProofCand *)lp_idmap_lookup(cmap, &subj);
            if (!c) continue;
            record_standing_vals(c, hh[i].rating, hh[i].deviation, hh[i].matches);
            if ((lp_id_eq(&pred, &p_decl_sig) || lp_id_eq(&pred, &p_formal_stmt) ||
                 lp_id_eq(&pred, &p_def_form) || lp_id_eq(&pred, &p_formula)) && !c->has_sig) {
                c->sig_id = obj; c->has_sig = 1;
            } else if (lp_id_eq(&pred, &p_impl_by) && !c->has_proof) {
                c->proof_id = obj; c->has_proof = 1;
            } else if (lp_id_eq(&pred, &p_decl_id) && !c->has_name) {
                c->name_id = obj; c->has_name = 1;
            } else if (lp_id_eq(&pred, &p_author) && !c->has_author) {
                c->author_id = obj; c->has_author = 1;
            } else if (lp_id_eq(&pred, &p_proof_uses) && c->nsteps < LP_TRAJ_MAX_LEN - 1) {
                int dup = 0;
                for (int s = 0; s < c->nsteps; s++) if (lp_id_eq(&c->steps[s], &obj)) { dup = 1; break; }
                if (!dup) c->steps[c->nsteps++] = obj;
            }
        }
        free(hh);

        /* Populate shared LpTrajField with every theorem's [signature, proof / proof_steps...] trajectory. */
        for (size_t i = 0; i < ncands; i++) {
            ProofCand *c = (ProofCand *)lp_idmap_at(cmap, i);
            if (!c->has_sig && !c->has_proof && c->nsteps == 0) continue;

            lp_vertex vx[LP_TRAJ_MAX_LEN];
            size_t nv = 0;
            if (c->has_sig)   vx[nv++] = (lp_vertex){ .id = c->sig_id, .run = 1 };
            if (c->has_proof) vx[nv++] = (lp_vertex){ .id = c->proof_id, .run = 1 };
            for (int s = 0; s < c->nsteps && nv < (size_t)LP_TRAJ_MAX_LEN; s++)
                vx[nv++] = (lp_vertex){ .id = c->steps[s], .run = 1 };
            if (nv == 0) vx[nv++] = (lp_vertex){ .id = c->decl_id, .run = 1 };

            lp_rating r = { c->rating, c->deviation, LP_GLICKO_VOLATILITY };
            double conf = lp_confidence(&r, 1.0);
            double w = (conf > 0.05 ? conf : 0.05) * (1.0 + (double)c->anchor_hits);
            int before = tf->ncurves;
            lp_traj_field_add_curve(tf, vx, nv, 0, conf, w, c->matches, c->anchor_dist, c->from_knn);
            if (tf->ncurves > before) c->curve_idx = before;
            if (c->from_knn) tf->knn_hits++;
            else tf->exact_hits++;
        }

        /* 6. ONE batched coords_of resolving real 4D entity.coord curves in LpTrajField. */
        if (tf->ncurves > 0) {
            lp_traj_field_resolve_coords(pg, tf, &out->db_probes);
        }
        out->traj_curves = tf->ncurves;
        out->knn_hits = tf->knn_hits;
        out->exact_hits = tf->exact_hits;

        /* Score & rank candidates using Glicko-2 confidence + 4D Fréchet/DTW alignment on resolved curves. */
        LpProofHit ranked[PROOF_MAX_CANDS];
        int nr = 0;
        for (size_t i = 0; i < ncands && nr < PROOF_MAX_CANDS; i++) {
            ProofCand *c = (ProofCand *)lp_idmap_at(cmap, i);
            if (!c->has_sig && !c->has_proof && c->nsteps == 0) continue;

            lp_rating r = { c->rating, c->deviation, LP_GLICKO_VOLATILITY };
            double conf = lp_confidence(&r, 1.0);
            double fdist = -1.0;
            double geom_bonus = 0.0;

            if (c->curve_idx >= 0 && c->curve_idx < tf->ncurves && tf->curves[c->curve_idx].plen > 0) {
                const LpTrajCurve *tc = &tf->curves[c->curve_idx];
                double d_f = lp_curve_distance4(LP_CURVE_FRECHET_SUB, 0.0, qd.pts, (size_t)qd.n, tc->pts, (size_t)tc->plen, NULL, NULL);
                double d_d = lp_curve_distance4(LP_CURVE_DTW, 0.0, qd.pts, (size_t)qd.n, tc->pts, (size_t)tc->plen, NULL, NULL);
                if (isfinite(d_f) && d_f >= 0.0) {
                    fdist = d_f;
                    double blend = (isfinite(d_d) && d_d >= 0.0) ? (0.65 * d_f + 0.35 * d_d) : d_f;
                    geom_bonus = exp(-2.0 * blend);
                }
            }
            /* Also evaluate global field kernel alignment for non-empty TrajField. */
            double field_val = 0.0, field_w = 0.0;
            if (tf->ncurves > 0 && lp_traj_field_score_curve(tf, qd.pts, (size_t)qd.n, 1, &field_val, &field_w)) {
                (void)field_val; (void)field_w;
            }

            double score = (c->from_knn ? 0.55 : 1.0)
                         + 0.85 * conf
                         + 0.45 * log1p((double)c->anchor_hits)
                         + 0.70 * geom_bonus
                         + (c->has_proof || c->nsteps > 0 ? 0.30 : 0.0)
                         - 0.35 * c->anchor_dist;

            LpProofHit h;
            memset(&h, 0, sizeof h);
            h.declaration_id = c->decl_id;
            if (c->has_sig) h.signature_id = c->sig_id;
            if (c->has_proof) h.proof_id = c->proof_id;
            h.name_id = c->has_name ? c->name_id : c->decl_id;
            h.rating = c->rating;
            h.deviation = c->deviation;
            h.confidence = conf;
            h.score = score;
            h.frechet_dist = fdist;
            h.matches = c->matches;
            h.proof_steps = c->nsteps;
            h.from_knn = c->from_knn;
            ranked[nr++] = h;
        }

        if (nr > 1) lp_sort(ranked, (size_t)nr, sizeof(LpProofHit), cmp_proof_hit);
        int take = nr < limit ? nr : limit;

        /* 7. Realize top hits in one batched Reader pass. */
        Reader *rd = reader_new(pg);
        if (rd && take > 0) {
            lp_vec(lp_id) want = { 0 };
            for (int i = 0; i < take; i++) {
                ProofCand *c = (ProofCand *)lp_idmap_lookup(cmap, &ranked[i].declaration_id);
                lp_push(&want, ranked[i].name_id);
                if (c && c->has_sig) lp_push(&want, c->sig_id);
                if (c && c->has_proof) lp_push(&want, c->proof_id);
                if (c && c->has_author) lp_push(&want, c->author_id);
                if (c && !c->has_proof && c->nsteps > 0) {
                    int m = c->nsteps < 6 ? c->nsteps : 6;
                    for (int s = 0; s < m; s++) lp_push(&want, c->steps[s]);
                }
            }
            if (want.n > 0) {
                size_t nu = lp_ids_unique(want.v, want.n);
                reader_prefetch(rd, want.v, nu, 360);
                out->db_probes += reader_trips(rd);
            }
            lp_vec_free(&want);

            for (int i = 0; i < take; i++) {
                ProofCand *c = (ProofCand *)lp_idmap_lookup(cmap, &ranked[i].declaration_id);
                char *nt = reader_text(rd, &ranked[i].name_id, 120);
                copy_trimmed(ranked[i].name, sizeof ranked[i].name, nt);
                free(nt);

                if (c && c->has_sig) {
                    char *st = reader_text(rd, &c->sig_id, 240);
                    copy_trimmed(ranked[i].signature, sizeof ranked[i].signature, st);
                    free(st);
                }
                if (c && c->has_proof) {
                    char *pt = reader_text(rd, &c->proof_id, 360);
                    copy_trimmed(ranked[i].proof_preview, sizeof ranked[i].proof_preview, pt);
                    free(pt);
                } else if (c && c->nsteps > 0) {
                    /* Metamath proof-step trajectory preview: join lemma labels in order. */
                    lp_buf pb = { 0 };
                    lp_buf_cstr(&pb, "uses: ");
                    int m = c->nsteps < 6 ? c->nsteps : 6;
                    for (int s = 0; s < m; s++) {
                        if (s > 0) lp_buf_cstr(&pb, " -> ");
                        char *st = reader_text(rd, &c->steps[s], 48);
                        lp_buf_cstr(&pb, st ? st : "?");
                        free(st);
                    }
                    lp_buf_byte(&pb, 0);
                    copy_trimmed(ranked[i].proof_preview, sizeof ranked[i].proof_preview, (const char *)pb.b);
                    lp_buf_free(&pb);
                }
                if (c && c->has_author) {
                    char *at = reader_text(rd, &c->author_id, 120);
                    copy_trimmed(ranked[i].author, sizeof ranked[i].author, at);
                    free(at);
                }
                out->hits[i] = ranked[i];
            }
            out->nhits = take;
        }
        reader_free(rd);
    }

    if (tf) lp_traj_field_free(tf);
    if (cmap) lp_idmap_free(cmap);

    if (out->nhits == 0) {
        out->abstained = 1;
        snprintf(out->source, sizeof out->source, "abstained");
        snprintf(out->reason, sizeof out->reason, "no witnessed proof trajectory matches query");
    } else if (out->exact_hits > 0 && out->knn_hits > 0) {
        snprintf(out->source, sizeof out->source, "exact+knn4d+frechet");
    } else if (out->exact_hits > 0) {
        snprintf(out->source, sizeof out->source, "exact+trajectory+frechet");
    } else {
        snprintf(out->source, sizeof out->source, "knn4d+frechet");
    }
    out->wall_us = (os_monotonic_ns() - t0_ns) / 1000u;
    return 0;
}

static void json_put_id(lp_buf *b, const lp_id *id){
    char hex[33];
    id_text(id, hex);
    lp_buf_byte(b, '"');
    lp_buf_put(b, hex, 32);
    lp_buf_byte(b, '"');
}

void lp_proof_result_json(const LpProofResult *res, lp_buf *b){
    if (!res || !b) return;
    char num[128];
    lp_buf_cstr(b, "{\"query_id\":"); json_put_id(b, &res->query_id);
    lp_buf_cstr(b, ",\"abstained\":"); lp_buf_cstr(b, res->abstained ? "true" : "false");
    lp_buf_cstr(b, ",\"source\":"); lp_json_cstr(b, res->source);
    if (res->abstained) {
        lp_buf_cstr(b, ",\"reason\":"); lp_json_cstr(b, res->reason);
    }
    snprintf(num, sizeof num, ",\"traj_curves\":%d,\"exact_hits\":%d,\"knn_hits\":%d,\"math_crosswalks\":%d,\"db_probes\":%llu,\"wall_us\":%llu,\"hits\":[",
             res->traj_curves, res->exact_hits, res->knn_hits, res->math_crosswalks,
             (unsigned long long)res->db_probes, (unsigned long long)res->wall_us);
    lp_buf_cstr(b, num);
    for (int i = 0; i < res->nhits; i++) {
        const LpProofHit *h = &res->hits[i];
        if (i > 0) lp_buf_byte(b, ',');
        lp_buf_cstr(b, "{\"declaration_id\":"); json_put_id(b, &h->declaration_id);
        lp_buf_cstr(b, ",\"name\":"); lp_json_cstr(b, h->name);
        lp_buf_cstr(b, ",\"signature\":"); lp_json_cstr(b, h->signature);
        lp_buf_cstr(b, ",\"proof\":"); lp_json_cstr(b, h->proof_preview);
        if (h->author[0]) {
            lp_buf_cstr(b, ",\"author\":"); lp_json_cstr(b, h->author);
        }
        snprintf(num, sizeof num, ",\"rating\":%.2f,\"deviation\":%.2f,\"confidence\":%.4f,\"score\":%.4f,\"matches\":%lld,\"proof_steps\":%d,\"from_knn\":%s",
                 h->rating, h->deviation, h->confidence, h->score,
                 (long long)h->matches, h->proof_steps, h->from_knn ? "true" : "false");
        lp_buf_cstr(b, num);
        if (h->frechet_dist >= 0.0) {
            snprintf(num, sizeof num, ",\"frechet_dist\":%.6f", h->frechet_dist);
            lp_buf_cstr(b, num);
        }
        lp_buf_byte(b, '}');
    }
    lp_buf_cstr(b, "]}");
}

int cmd_proof(int argc, char **argv){
    const char *conn = laplace_db();
    const char *wit_csv = NULL;
    int limit = 8;
    int want_json = 0;
    int a = opts(argc, argv, (const Opt[]){
        { "-d",            's', &conn,      0 },
        { "--witness-ids", 's', &wit_csv,   0 },
        { "--limit",       'i', &limit,     0 },
        { "-n",            'i', &limit,     0 },
        { "--json",        'b', &want_json, 1 },
        { 0 }
    });
    if (a >= argc) {
        fputs("usage: laplace proof [-d conninfo] [--witness-ids ID,...] [--limit N] [--json] GOAL...\n", stderr);
        return 2;
    }

    lp_buf goal = { 0 };
    for (int i = a; i < argc; i++) {
        if (i > a) lp_buf_byte(&goal, ' ');
        lp_buf_cstr(&goal, argv[i]);
    }
    lp_buf_byte(&goal, 0);

    lp_id wits[LP_PROOF_MAX_WITNESSES];
    int nwits = 0, scoped = 0;
    if (wit_csv) {
        scoped = 1;
        const char *p = wit_csv;
        while (*p) {
            while (*p == ',' || *p == ' ') p++;
            if (!*p) break;
            if (nwits == LP_PROOF_MAX_WITNESSES) {
                fprintf(stderr, "proof: --witness-ids accepts at most %d IDs\n", LP_PROOF_MAX_WITNESSES);
                lp_buf_free(&goal);
                return 2;
            }
            const char *end = p;
            while (*end && *end != ',' && *end != ' ') end++;
            if ((size_t)(end - p) != 32 || !lp_id_unhex(p, &wits[nwits])) {
                fprintf(stderr, "proof: invalid witness ID in --witness-ids\n");
                lp_buf_free(&goal);
                return 2;
            }
            nwits++;
            p = end;
        }
    }

    PGconn *pg = db_read(conn);
    LpProofResult res;
    int rc = lp_proof_search(pg, (const char *)goal.b, wits, nwits, scoped, limit, &res);
    PQfinish(pg);
    lp_buf_free(&goal);
    if (rc != 0) return rc;

    if (want_json) {
        lp_buf out = { 0 };
        lp_proof_result_json(&res, &out);
        lp_buf_byte(&out, '\n');
        fwrite(out.b, 1, out.n, stdout);
        lp_buf_free(&out);
    } else if (res.abstained) {
        printf("abstained: %s\n", res.reason);
    } else {
        printf("proof search (%s): %d hits, %d TrajField curves (%d exact, %d knn4d, %d math crosswalks, %llu probes, %.1f ms)\n",
               res.source, res.nhits, res.traj_curves, res.exact_hits, res.knn_hits, res.math_crosswalks,
               (unsigned long long)res.db_probes, (double)res.wall_us / 1000.0);
        for (int i = 0; i < res.nhits; i++) {
            const LpProofHit *h = &res.hits[i];
            char idh[33]; id_text(&h->declaration_id, idh);
            printf("  %d. %-28s score=%.3f rating=%.0f±%.0f frechet=%.4f %s\n",
                   i + 1, h->name[0] ? h->name : idh, h->score, h->rating, h->deviation,
                   h->frechet_dist >= 0.0 ? h->frechet_dist : -1.0,
                   h->from_knn ? "[knn4d]" : "[exact]");
            if (h->signature[0]) printf("     sig:   %s\n", h->signature);
            if (h->proof_preview[0]) printf("     proof: %s\n", h->proof_preview);
        }
    }
    return 0;
}
