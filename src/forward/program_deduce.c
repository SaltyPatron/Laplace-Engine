/* Bounded cross-corpus A + B -> C deductive closure under DerivedCalculation (0.70).
 *
 * Strictly firmware-driven (specialize / generalize / attribute_predicate / activity
 * relations from substrate.firmware, respecting active firmware only/refuse/refuse_witness
 * policies), anti-hub guarded via exact holder_claim_counts_of() pivot degree bounds,
 * novelty-checked against consensus, cross-witness scored via LP_SQL_ATTESTED_WITNESS,
 * and published into the 4-table substrate with explicit "derived from" premise links
 * so `laplace forget` cleanly rolls back every derived claim with zero residual rows. */
#include "engine.h"
#include "query.h"
#include "internal_firmware.h"
#include "program_internal.h"
#include "laplace/json.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    lp_id subj, rel, obj, claim_id;
    double conf;
    int kind; /* 1=generalize, 2=specialize, 3=attribute, 4=activity */
} DeduceEdge;

typedef struct {
    lp_id subj, rel, obj, claim_id;
    lp_id pivot, premise1, premise2;
    double conf;
    int cross_source;
    int law; /* 1=transitive taxonomy, 2=taxonomic property/capability inheritance */
    size_t anchor_idx;
} DerivedCandidate;

static int fw_rel_in(const lp_id *list, int n, const lp_id *rel){
    for (int i = 0; i < n; i++) if (lp_id_eq(&list[i], rel)) return 1;
    return 0;
}

static int fw_rel_allowed(const Firmware *fw, const lp_id *rel){
    if (fw->nonly_predicate > 0 && !fw_rel_in(fw->id.only, fw->nonly_predicate, rel)) return 0;
    if (fw->nrefuse_predicate > 0 && fw_rel_in(fw->id.refuse, fw->nrefuse_predicate, rel)) return 0;
    return 1;
}

static int deduce_rel_kind(const Firmware *fw, const lp_id *rel){
    if (!fw_rel_allowed(fw, rel)) return 0;
    if (fw_rel_in(fw->id.generalize, fw->ngeneralize_relation, rel)) return 1;
    if (fw_rel_in(fw->id.specialize, fw->nspecialize_relation, rel)) return 2;
    if (fw_rel_in(fw->id.attribute, fw->nattribute_predicate, rel)) return 3;
    if (fw_rel_in(fw->id.activity, fw->nactivity, rel)) {
        /* Exclude morphological/lexicalization links (e.g. lemma) from semantic capability inheritance. */
        if (fw_rel_in(fw->id.sense_rel, fw->nsense_predicate, rel)) return 0;
        if (fw->nframe > FB_LEMMA && lp_id_eq(&fw->id.frame[FB_LEMMA], rel)) return 0;
        return 4;
    }
    return 0;
}

static int cmp_derived_cand(const void *a, const void *b){
    const DerivedCandidate *x = (const DerivedCandidate *)a;
    const DerivedCandidate *y = (const DerivedCandidate *)b;
    if (x->cross_source != y->cross_source) return x->cross_source > y->cross_source ? -1 : 1;
    if (x->conf != y->conf) return x->conf > y->conf ? -1 : 1;
    return lp_id_cmp(&x->claim_id, &y->claim_id);
}

typedef struct { int begin, end; } WitRange;

/* Mark candidates whose premise1 and premise2 have at least one distinct positive witness. */
static void score_cross_source(State *st, DerivedCandidate *cands, size_t n){
    PGconn *pg=st->pg;
    if (!pg || !n) return;
    if (st->fw->nobservation_witness && !lp_program_witnesses(st)) return;
    lp_idmap *claims = lp_idmap_sized(sizeof(WitRange));
    for (size_t i = 0; i < n; i++) {
        lp_idmap_put(claims, &cands[i].premise1, NULL);
        lp_idmap_put(claims, &cands[i].premise2, NULL);
    }
    size_t nc = lp_idmap_count(claims);
    if (!nc) { lp_idmap_free(claims); return; }
    for (size_t i = 0; i < nc; i++) *(WitRange *)lp_idmap_at(claims, i) = (WitRange){0, 0};

    Args args = {0};
    arg_ids(&args, lp_idmap_keys(claims), nc);
    PGresult *q = db_call(pg, LP_SQL_ATTESTED_WITNESS, &args);
    args_free(&args);
    int rows = PQntuples(q);
    lp_id *wits = lp_alloc((size_t)(rows ? rows : 1) * sizeof *wits);
    int nw = 0;
    for (int r = 0; r < rows; r++) {
        if (lp_observation_source(st,col_id(q,r,1))) continue;
        double games = col_f64(q, r, 2);
        if (!(games > 0.0 && col_f64(q, r, 4) * 2.0 > games && col_f64(q, r, 6) > 0.0)) continue;
        WitRange *rg = lp_idmap_lookup(claims, col_id(q, r, 0));
        if (!rg) continue;
        if (!rg->end) rg->begin = nw;
        wits[nw++] = *col_id(q, r, 1);
        rg->end = nw;
    }
    PQclear(q);

    for (size_t i = 0; i < n; i++) {
        const WitRange *r1 = lp_idmap_lookup(claims, &cands[i].premise1);
        const WitRange *r2 = lp_idmap_lookup(claims, &cands[i].premise2);
        if (!r1 || !r2 || r1->end <= r1->begin || r2->end <= r2->begin) continue;
        /* Strictly cross-source: no single witness attests both premise1 and premise2. */
        int shared = 0;
        for (int a = r1->begin; a < r1->end && !shared; a++) {
            for (int b = r2->begin; b < r2->end && !shared; b++) {
                if (lp_id_eq(&wits[a], &wits[b])) shared = 1;
            }
        }
        cands[i].cross_source = !shared;
    }
    lp_free(wits);
    lp_idmap_free(claims);
}

/* Recompose exact Ref from stored UTF-8 text and verify identity before witnessing. */
static int ref_from_stored_id(Reader *rd, const lp_id *id, Ref *out){
    size_t len = 0;
    char *txt = reader_full_text(rd, id, &len);
    if (!txt || !len) { free(txt); return 0; }
    Ref r = text_ref(CTX[0], (const uint8_t *)txt, len);
    free(txt);
    if (!lp_id_eq(&r.id, id)) return 0;
    r.said = r.outcome = r.position = r.spare = 0;
    *out = r;
    return 1;
}

int lp_program_deduce(PGconn *pg, const Firmware *fw_in, const char *witness_name,
                      const char *const *seeds, int nseeds,
                      int max_pivot_degree, int max_per_anchor, int limit,
                      double min_conf, int cross_only, int dry, int as_json,
                      FILE *out_stream, lp_id *trunk_out, int *emitted_out){
    if (emitted_out) *emitted_out = 0;
    if (trunk_out) *trunk_out = (lp_id){{0}};
    if (!pg || !fw_in || !seeds || nseeds <= 0) return 2;

    Firmware fw = *fw_in;
    char ferr[256] = "";
    if (!fw.id.ready && firmware_ids_checked(&fw, ferr, sizeof ferr) != 0) {
        fprintf(stderr, "laplace deduce: firmware resolution failed: %s\n", ferr);
        return 1;
    }
    const InternalCostEnvelope *env = lp_internal_envelope();
    if (max_pivot_degree < 0 || max_per_anchor < 0 || limit < 0 || min_conf < 0.0) {
        fprintf(stderr, "laplace deduce: negative work bound or min_conf rejected\n");
        return 2;
    }
    if (max_pivot_degree == 0) max_pivot_degree = env->deduce_pivot;
    if (max_per_anchor == 0) max_per_anchor = env->deduce_anchor;
    if (limit == 0) limit = env->deduce_limit;
    if (!witness_name || !*witness_name) witness_name = "laplace.derived.closure";
    const char *derive_pred = fw.nprovenance_predicate > 0
        ? fw.provenance_predicate[fw.nprovenance_predicate - 1] : NULL;
    if (!dry && (!derive_pred || !*derive_pred)) {
        fprintf(stderr, "laplace deduce: firmware declares no provenance_predicate for derivation links\n");
        return 2;
    }

    double t0 = now();
    Reader *rd = reader_new(pg);
    lp_text *tc = lp_text_new(T0);

    /* Apply firmware `refuse witness` policy via the shared forward-pass scope resolver. */
    State wst = {0};
    wst.pg = pg;
    wst.rd = rd;
    wst.fw = &fw;
    lp_program_apply_refuse_witness_scope(&wst);
    const lp_id *wscope = wst.witness_scope;
    int nwscope = wst.nwitness_scope;
    int wscoped = wst.witness_scoped;

    /* 1. Resolve seeds (exact 32-hex ID or UTF-8 text handle + attested CILI concepts). */
    typedef struct { lp_id word, lang; int has_word; } AnchorOrigin;
    lp_idmap *anchor_set = lp_idmap_sized(sizeof(AnchorOrigin));
    lp_vec(lp_id) raw_seeds = {0};
    for (int i = 0; i < nseeds; i++) {
        lp_id id = {{0}};
        if (strlen(seeds[i]) == 32 && lp_id_unhex(seeds[i], &id)) {
            bool fresh = false;
            AnchorOrigin *ao = (AnchorOrigin *)lp_idmap_get(anchor_set, &id, &fresh);
            if (fresh) *ao = (AnchorOrigin){ .word = id, .lang = {{0}}, .has_word = 0 };
            lp_push(&raw_seeds, id);
        } else {
            lp_id tid = lp_text_decompose(tc, (const uint8_t *)seeds[i], strlen(seeds[i]), NULL, NULL).id;
            bool fresh = false;
            AnchorOrigin *ao = (AnchorOrigin *)lp_idmap_get(anchor_set, &tid, &fresh);
            if (fresh) *ao = (AnchorOrigin){ .word = tid, .lang = {{0}}, .has_word = 1 };
            lp_push(&raw_seeds, tid);
        }
    }
    /* Expand lexicalized seed words to their attested CILI concepts via firmware lexicalization. */
    Lexicalization lex = {0};
    int has_lex = lexicalization_of(tc, &fw, &lex) && lex.np > 0 && !lp_id_eq(&lex.sense, &(lp_id){{0}});
    if (has_lex) {
        int nh = 0;
        Hold *hs = holds_relations_scoped(pg, raw_seeds.v, (int)raw_seeds.n, &lex.sense, wscope, nwscope, wscoped, &nh);
        lp_vec(lp_id) senses = {0};
        lp_vec(lp_id) sense_words = {0};
        for (int r = 0; r < nh; r++) {
            if (!hs[r].claim || !hs[r].stood || !(hs[r].r.rating > LP_GLICKO_RATING)) continue;
            if (hs[r].src < 0 || (size_t)hs[r].src >= raw_seeds.n) continue;
            lp_path sp = lp_path_of(hs[r].path, (size_t)hs[r].path_len);
            if (sp.n == 3) {
                lp_id rel_id = lp_path_id(sp, 1);
                if (lp_id_eq(&rel_id, &lex.sense)) {
                    lp_push(&senses, lp_path_id(sp, 2));
                    lp_push(&sense_words, raw_seeds.v[hs[r].src]);
                }
            }
        }
        holds_free(hs, nh);
        if (senses.n > 0) {
            reader_prefetch_direct(rd, senses.v, senses.n);
            lp_id *parts = lp_alloc((size_t)lex.np * sizeof *parts);
            for (size_t i = 0; i < senses.n; i++) {
                if (reader_parts(rd, &senses.v[i], parts, (size_t)lex.np) == (size_t)lex.np) {
                    bool fresh = false;
                    AnchorOrigin *ao = (AnchorOrigin *)lp_idmap_get(anchor_set, &parts[lex.concept], &fresh);
                    if (fresh || !ao->has_word) {
                        *ao = (AnchorOrigin){
                            .word = sense_words.v[i],
                            .lang = (lex.lang >= 0 && lex.lang < lex.np) ? parts[lex.lang] : (lp_id){{0}},
                            .has_word = 1
                        };
                    }
                }
            }
            lp_free(parts);
        }
        lp_vec_free(&sense_words);
        lp_vec_free(&senses);
    }
    lp_vec_free(&raw_seeds);

    size_t nanc = lp_idmap_count(anchor_set);
    if (!nanc) { lp_idmap_free(wst.registered_sources); free(wst.owned_witness_scope); lp_idmap_free(anchor_set); lp_text_free(tc); reader_free(rd); return 0; }
    const lp_id *anc_keys = lp_idmap_keys(anchor_set);

    /* 2. Hop-1: read positive attested 3-part outgoing taxonomic edges [A, R1, B]. */
    if (fw.fan <= 0) {
        fprintf(stderr, "laplace deduce: firmware declares non-positive fan (%d)\n", fw.fan);
        lp_idmap_free(wst.registered_sources); free(wst.owned_witness_scope); lp_idmap_free(anchor_set); lp_text_free(tc); reader_free(rd);
        return 2;
    }
    int fan = fw.fan;
    int *hub1 = lp_zalloc(nanc * 2 * sizeof *hub1);
    int nh1 = 0;
    Hold *h1 = holds_capped_scoped(pg, anc_keys, (int)nanc, fan, 1, 1, wscope, nwscope, wscoped, hub1, &nh1);
    lp_free(hub1);

    lp_vec(DeduceEdge) hop1 = {0};
    lp_idmap *pivot_set = lp_idmap_new();
    for (int r = 0; r < nh1; r++) {
        if (!h1[r].claim || !h1[r].stood || h1[r].matches <= 0 || !(h1[r].r.rating > LP_GLICKO_RATING)) continue;
        if (h1[r].src < 0 || (size_t)h1[r].src >= nanc) continue;
        lp_path gp = lp_path_of(h1[r].path, (size_t)h1[r].path_len);
        lp_claim_parts p;
        if (!lp_claim_decode(gp, &p) || p.arity != 3) continue;
        if (!lp_id_eq(&p.subj, &anc_keys[h1[r].src]) || lp_id_eq(&p.subj, &p.obj)) continue;
        int rk = deduce_rel_kind(&fw, &p.rel);
        if (rk != 1 && rk != 2) continue; /* Hop-1 must be taxonomic generalize or specialize. */
        double c1 = lp_confidence(&h1[r].r, fw.k);
        if (!(c1 > 0.0)) continue;
        lp_push(&hop1, ((DeduceEdge){
            .subj = p.subj, .rel = p.rel, .obj = p.obj, .claim_id = h1[r].entity, .conf = c1, .kind = rk
        }));
        lp_idmap_put(pivot_set, &p.obj, NULL);
    }
    holds_free(h1, nh1);

    /* 3. Anti-hub pivot degree gate: reject pivots with claim degree > max_pivot_degree. */
    size_t npiv_all = lp_idmap_count(pivot_set);
    lp_idmap *bounded_pivots = lp_idmap_new();
    int pivots_pruned = 0;
    if (npiv_all > 0) {
        int64_t *pdeg = lp_zalloc(npiv_all * sizeof *pdeg);
        holder_claim_counts_of(pg, lp_idmap_keys(pivot_set), (int)npiv_all, pdeg);
        for (size_t i = 0; i < npiv_all; i++) {
            if (pdeg[i] > 0 && pdeg[i] <= (int64_t)max_pivot_degree)
                lp_idmap_put(bounded_pivots, lp_idmap_key(pivot_set, i), NULL);
            else
                pivots_pruned++;
        }
        lp_free(pdeg);
    }
    lp_idmap_free(pivot_set);

    /* 4. Hop-2: probe bounded pivots B -> [B, R2, C] and synthesize novel [A, R_out, C]. */
    size_t npiv = lp_idmap_count(bounded_pivots);
    lp_vec(DerivedCandidate) cands = {0};
    lp_idmap *cand_dedup = lp_idmap_sized(sizeof(size_t));
    if (npiv > 0) {
        const lp_id *piv_keys = lp_idmap_keys(bounded_pivots);
        int *hub2 = lp_zalloc(npiv * 2 * sizeof *hub2);
        int nh2 = 0;
        Hold *h2 = holds_capped_scoped(pg, piv_keys, (int)npiv, max_pivot_degree, 1, 1, wscope, nwscope, wscoped, hub2, &nh2);
        lp_free(hub2);

        /* Index hop-2 edges by pivot index, and also collect attested lexicalizations
         * of CILI pivots (via firmware sense_predicate or [word, lang, concept]) so
         * taxonomic generalizations bridge across corpora (e.g. WordNet -> ConceptNet/ATOMIC). */
        typedef struct { size_t begin, end; } EdgeRange;
        typedef struct { size_t piv_idx; lp_id word, lang; double conf; } PivLex;
        lp_vec(DeduceEdge) hop2 = {0};
        lp_vec(PivLex) piv_lex_raw = {0};
        lp_vec(lp_id) piv_senses = {0};
        lp_vec(size_t) piv_sense_idx = {0};
        lp_vec(double) piv_sense_conf = {0};
        for (int r = 0; r < nh2; r++) {
            if (!h2[r].claim || !h2[r].stood || h2[r].matches <= 0 || !(h2[r].r.rating > LP_GLICKO_RATING)) continue;
            if (h2[r].src < 0 || (size_t)h2[r].src >= npiv) continue;
            lp_path gp = lp_path_of(h2[r].path, (size_t)h2[r].path_len);
            lp_claim_parts p;
            if (!lp_claim_decode(gp, &p) || p.arity != 3) continue;
            double c2 = lp_confidence(&h2[r].r, fw.k);
            if (!(c2 > 0.0)) continue;
            if (lp_id_eq(&p.subj, &piv_keys[h2[r].src]) && !lp_id_eq(&p.subj, &p.obj)) {
                int rk = deduce_rel_kind(&fw, &p.rel);
                if (rk) {
                    lp_push(&hop2, ((DeduceEdge){
                        .subj = p.subj, .rel = p.rel, .obj = p.obj, .claim_id = h2[r].entity, .conf = c2, .kind = rk
                    }));
                } else if (has_lex && fw_rel_in(fw.id.sense_rel, fw.nsense_predicate, &p.rel)) {
                    lp_push(&piv_senses, p.obj);
                    lp_push(&piv_sense_idx, (size_t)h2[r].src);
                    lp_push(&piv_sense_conf, c2);
                }
            } else if (lp_id_eq(&p.obj, &piv_keys[h2[r].src]) && !lp_id_eq(&p.subj, &p.obj)) {
                if (fw_rel_in(fw.id.sense_rel, fw.nsense_predicate, &p.rel)) {
                    lp_push(&piv_lex_raw, ((PivLex){
                        .piv_idx = (size_t)h2[r].src, .word = p.subj, .lang = {{0}}, .conf = c2
                    }));
                } else {
                    /* Attested 3-part lexicalization tuple [word, lang_code, concept] */
                    lp_push(&piv_lex_raw, ((PivLex){
                        .piv_idx = (size_t)h2[r].src, .word = p.subj, .lang = p.rel, .conf = c2
                    }));
                }
            }
        }
        holds_free(h2, nh2);

        if (has_lex && piv_senses.n > 0) {
            reader_prefetch_direct(rd, piv_senses.v, piv_senses.n);
            lp_id *parts = lp_alloc((size_t)lex.np * sizeof *parts);
            for (size_t i = 0; i < piv_senses.n; i++) {
                if (reader_parts(rd, &piv_senses.v[i], parts, (size_t)lex.np) == (size_t)lex.np) {
                    lp_id plang = (lex.lang >= 0 && lex.lang < lex.np) ? parts[lex.lang] : (lp_id){{0}};
                    lp_push(&piv_lex_raw, ((PivLex){
                        .piv_idx = piv_sense_idx.v[i], .word = parts[0], .lang = plang, .conf = piv_sense_conf.v[i]
                    }));
                }
            }
            lp_free(parts);
        }
        lp_vec_free(&piv_senses);
        lp_vec_free(&piv_sense_idx);
        lp_vec_free(&piv_sense_conf);

        /* Collect unique bounded lexicalized pivot words (same anti-hub degree gate)
         * and read their attribute/activity claims for Law 2 cross-corpus inheritance. */
        lp_idmap *piv_word_set = lp_idmap_new();
        for (size_t i = 0; i < piv_lex_raw.n; i++) {
            if (lp_idmap_find(anchor_set, &piv_lex_raw.v[i].word) < 0)
                lp_idmap_put(piv_word_set, &piv_lex_raw.v[i].word, NULL);
        }
        lp_idmap *bounded_pwords = lp_idmap_new();
        size_t npw_all = lp_idmap_count(piv_word_set);
        if (npw_all > 0) {
            int64_t *pwdeg = lp_zalloc(npw_all * sizeof *pwdeg);
            holder_claim_counts_of(pg, lp_idmap_keys(piv_word_set), (int)npw_all, pwdeg);
            for (size_t i = 0; i < npw_all; i++) {
                if (pwdeg[i] > 0 && pwdeg[i] <= (int64_t)max_pivot_degree)
                    lp_idmap_put(bounded_pwords, lp_idmap_key(piv_word_set, i), NULL);
            }
            lp_free(pwdeg);
        }
        lp_idmap_free(piv_word_set);

        size_t npw = lp_idmap_count(bounded_pwords);
        EdgeRange *pwrange = NULL;
        DeduceEdge *pw_edges = NULL;
        if (npw > 0) {
            const lp_id *pw_keys = lp_idmap_keys(bounded_pwords);
            int *hubw = lp_zalloc(npw * 2 * sizeof *hubw);
            int nhw = 0;
            Hold *hw2 = holds_capped_scoped(pg, pw_keys, (int)npw, max_pivot_degree, 1, 1, wscope, nwscope, wscoped, hubw, &nhw);
            lp_free(hubw);
            lp_vec(DeduceEdge) we = {0};
            for (int r = 0; r < nhw; r++) {
                if (!hw2[r].claim || !hw2[r].stood || hw2[r].matches <= 0 || !(hw2[r].r.rating > LP_GLICKO_RATING)) continue;
                if (hw2[r].src < 0 || (size_t)hw2[r].src >= npw) continue;
                lp_path gp = lp_path_of(hw2[r].path, (size_t)hw2[r].path_len);
                lp_claim_parts p;
                if (!lp_claim_decode(gp, &p) || p.arity != 3) continue;
                if (!lp_id_eq(&p.subj, &pw_keys[hw2[r].src]) || lp_id_eq(&p.subj, &p.obj)) continue;
                int rk = deduce_rel_kind(&fw, &p.rel);
                if (rk != 3 && rk != 4) continue; /* Attribute or activity inheritance only */
                double cw = lp_confidence(&hw2[r].r, fw.k);
                if (!(cw > 0.0)) continue;
                lp_push(&we, ((DeduceEdge){
                    .subj = p.subj, .rel = p.rel, .obj = p.obj, .claim_id = hw2[r].entity, .conf = cw, .kind = rk
                }));
            }
            holds_free(hw2, nhw);
            size_t *wcnt = lp_zalloc(npw * sizeof *wcnt);
            for (size_t j = 0; j < we.n; j++) {
                int64_t wi = lp_idmap_find(bounded_pwords, &we.v[j].subj);
                if (wi >= 0) wcnt[wi]++;
            }
            pwrange = lp_zalloc(npw * sizeof *pwrange);
            size_t wcur = 0;
            for (size_t i = 0; i < npw; i++) { pwrange[i].begin = wcur; wcur += wcnt[i]; pwrange[i].end = wcur; wcnt[i] = pwrange[i].begin; }
            pw_edges = lp_alloc((we.n ? we.n : 1) * sizeof *pw_edges);
            for (size_t j = 0; j < we.n; j++) {
                int64_t wi = lp_idmap_find(bounded_pwords, &we.v[j].subj);
                if (wi >= 0) pw_edges[wcnt[wi]++] = we.v[j];
            }
            lp_free(wcnt);
            lp_vec_free(&we);
        }

        /* Group hop2 by pivot using a simple offset index. */
        size_t *pcount = lp_zalloc(npiv * sizeof *pcount);
        for (size_t j = 0; j < hop2.n; j++) {
            int64_t pi = lp_idmap_find(bounded_pivots, &hop2.v[j].subj);
            if (pi >= 0) pcount[pi]++;
        }
        EdgeRange *prange = lp_zalloc(npiv * sizeof *prange);
        size_t cur = 0;
        for (size_t i = 0; i < npiv; i++) { prange[i].begin = cur; cur += pcount[i]; prange[i].end = cur; pcount[i] = prange[i].begin; }
        DeduceEdge *hop2_by_piv = lp_alloc((hop2.n ? hop2.n : 1) * sizeof *hop2_by_piv);
        for (size_t j = 0; j < hop2.n; j++) {
            int64_t pi = lp_idmap_find(bounded_pivots, &hop2.v[j].subj);
            if (pi >= 0) hop2_by_piv[pcount[pi]++] = hop2.v[j];
        }
        lp_free(pcount);
        lp_vec_free(&hop2);

        double hop_keep = lp_clamp01(1.0 - fw.lambda);
        for (size_t i = 0; i < hop1.n; i++) {
            const DeduceEdge *e1 = &hop1.v[i];
            int64_t pi = lp_idmap_find(bounded_pivots, &e1->obj);
            if (pi < 0) continue;
            int64_t ai = lp_idmap_find(anchor_set, &e1->subj);
            if (ai < 0) continue;
            const AnchorOrigin *ao = (const AnchorOrigin *)lp_idmap_at(anchor_set, (size_t)ai);

            /* Law 1 (transitive taxonomy) and Law 2a (direct concept attribute/activity). */
            for (size_t j = prange[pi].begin; j < prange[pi].end; j++) {
                const DeduceEdge *e2 = &hop2_by_piv[j];
                if (lp_id_eq(&e2->obj, &e1->subj) || lp_id_eq(&e2->obj, &e1->obj)) continue;
                int law = 0;
                lp_id out_rel = {{0}};
                if ((e1->kind == 1 && e2->kind == 1 && lp_id_eq(&e1->rel, &e2->rel)) ||
                    (e1->kind == 2 && e2->kind == 2 && lp_id_eq(&e1->rel, &e2->rel))) {
                    law = 1; /* Transitive taxonomy closure */
                    out_rel = e1->rel;
                } else if (e1->kind == 1 && (e2->kind == 3 || e2->kind == 4)) {
                    law = 2; /* Taxonomic property / capability inheritance */
                    out_rel = e2->rel;
                } else {
                    continue;
                }
                double conf = lp_cond_series(lp_cond_series(e1->conf, e2->conf), hop_keep);
                if (conf < min_conf) continue;
                lp_id parts[3] = { e1->subj, out_rel, e2->obj };
                lp_id cid = {{0}};
                lp_id_compose(parts, 3, &cid);
                bool fresh = false;
                size_t *slot = (size_t *)lp_idmap_get(cand_dedup, &cid, &fresh);
                if (fresh) {
                    *slot = cands.n;
                    lp_push(&cands, ((DerivedCandidate){
                        .subj = e1->subj, .rel = out_rel, .obj = e2->obj, .claim_id = cid,
                        .pivot = e1->obj, .premise1 = e1->claim_id, .premise2 = e2->claim_id,
                        .conf = conf, .cross_source = 0, .law = law, .anchor_idx = (size_t)ai
                    }));
                } else if (conf > cands.v[*slot].conf) {
                    cands.v[*slot].pivot = e1->obj;
                    cands.v[*slot].premise1 = e1->claim_id;
                    cands.v[*slot].premise2 = e2->claim_id;
                    cands.v[*slot].conf = conf;
                    cands.v[*slot].law = law;
                }
            }

            /* Law 2b (cross-corpus inheritance): taxonomic parent concept -> lexicalized parent word
             * in the seed's attested language -> ConceptNet/ATOMIC attribute/activity on the seed word. */
            if (e1->kind == 1 && ao && ao->has_word && npw > 0) {
                for (size_t lx = 0; lx < piv_lex_raw.n; lx++) {
                    if (piv_lex_raw.v[lx].piv_idx != (size_t)pi) continue;
                    if (!lp_id_eq(&ao->lang, &(lp_id){{0}}) &&
                        !lp_id_eq(&piv_lex_raw.v[lx].lang, &(lp_id){{0}}) &&
                        !lp_id_eq(&ao->lang, &piv_lex_raw.v[lx].lang))
                        continue;
                    int64_t wi = lp_idmap_find(bounded_pwords, &piv_lex_raw.v[lx].word);
                    if (wi < 0) continue;
                    for (size_t j = pwrange[wi].begin; j < pwrange[wi].end; j++) {
                        const DeduceEdge *e2 = &pw_edges[j];
                        if (lp_id_eq(&e2->obj, &ao->word) || lp_id_eq(&e2->obj, &e1->subj)) continue;
                        double conf = lp_cond_series(lp_cond_series(e1->conf, e2->conf), hop_keep);
                        if (conf < min_conf) continue;
                        lp_id parts[3] = { ao->word, e2->rel, e2->obj };
                        lp_id cid = {{0}};
                        lp_id_compose(parts, 3, &cid);
                        bool fresh = false;
                        size_t *slot = (size_t *)lp_idmap_get(cand_dedup, &cid, &fresh);
                        if (fresh) {
                            *slot = cands.n;
                            lp_push(&cands, ((DerivedCandidate){
                                .subj = ao->word, .rel = e2->rel, .obj = e2->obj, .claim_id = cid,
                                .pivot = piv_lex_raw.v[lx].word, .premise1 = e1->claim_id, .premise2 = e2->claim_id,
                                .conf = conf, .cross_source = 0, .law = 2, .anchor_idx = (size_t)ai
                            }));
                        } else if (conf > cands.v[*slot].conf) {
                            cands.v[*slot].pivot = piv_lex_raw.v[lx].word;
                            cands.v[*slot].premise1 = e1->claim_id;
                            cands.v[*slot].premise2 = e2->claim_id;
                            cands.v[*slot].conf = conf;
                            cands.v[*slot].law = 2;
                        }
                    }
                }
            }
        }
        lp_free(pw_edges);
        lp_free(pwrange);
        lp_idmap_free(bounded_pwords);
        lp_vec_free(&piv_lex_raw);
        lp_free(hop2_by_piv);
        lp_free(prange);
    }
    lp_idmap_free(cand_dedup);
    lp_idmap_free(bounded_pivots);
    lp_vec_free(&hop1);

    /* 5. Novelty gate: filter out any candidate claim already positively attested in consensus. */
    if (cands.n > 0) {
        lp_id *cids = lp_alloc(cands.n * sizeof *cids);
        lp_rating *cr = lp_zalloc(cands.n * sizeof *cr);
        int64_t *cm = lp_zalloc(cands.n * sizeof *cm);
        uint8_t *chas = lp_zalloc(cands.n);
        for (size_t i = 0; i < cands.n; i++) cids[i] = cands.v[i].claim_id;
        standings_of_ids(pg, cids, (int)cands.n, wscope, nwscope, wscoped, cr, cm, chas);
        size_t kept = 0;
        for (size_t i = 0; i < cands.n; i++) {
            if (chas[i] && cm[i] > 0 && cr[i].rating > LP_GLICKO_RATING) continue;
            cands.v[kept++] = cands.v[i];
        }
        cands.n = kept;
        lp_free(chas); lp_free(cm); lp_free(cr); lp_free(cids);
    }

    /* 6. Score cross-source witness independence, sort deterministically, enforce per-anchor & total budgets. */
    if (cands.n > 0) {
        score_cross_source(&wst, cands.v, cands.n);
        if (cross_only) {
            size_t kept = 0;
            for (size_t i = 0; i < cands.n; i++)
                if (cands.v[i].cross_source) cands.v[kept++] = cands.v[i];
            cands.n = kept;
        }
        if (cands.n > 1) lp_sort(cands.v, cands.n, sizeof(DerivedCandidate), cmp_derived_cand);
        int *per_anc = lp_zalloc(nanc * sizeof *per_anc);
        size_t kept = 0;
        for (size_t i = 0; i < cands.n && (int)kept < limit; i++) {
            size_t ai = cands.v[i].anchor_idx;
            if (per_anc[ai] >= max_per_anchor) continue;
            per_anc[ai]++;
            cands.v[kept++] = cands.v[i];
        }
        cands.n = kept;
        lp_free(per_anc);
    }

    /* 7. Prefetch text for rendering and verified Ref reconstruction. */
    if (cands.n > 0) {
        lp_idmap *need = lp_idmap_new();
        for (size_t i = 0; i < cands.n; i++) {
            lp_idmap_put(need, &cands.v[i].subj, NULL);
            lp_idmap_put(need, &cands.v[i].rel, NULL);
            lp_idmap_put(need, &cands.v[i].obj, NULL);
            lp_idmap_put(need, &cands.v[i].pivot, NULL);
        }
        reader_prefetch_closure(rd, lp_idmap_keys(need), lp_idmap_count(need), INT_MAX, LP_SAID_SKIP_DEFAULT);
        lp_idmap_free(need);
    }

    /* 8. Publish derived claims + "derived from" provenance under DerivedCalculation (0.70). */
    const lp_trust_class *dc = lp_trust_class_named("DerivedCalculation");
    double trust = dc ? dc->prior : 0.70;
    lp_id witness_trunk = {{0}};
    int admitted = 0;
    int rc = 0;

    if (!dry && cands.n > 0) {
        TABLE_EACH(x) x->keep = 0;
        Ref wref = text_ref(CTX[0], (const uint8_t *)witness_name, strlen(witness_name));
        Ref r_from = text_ref(CTX[0], (const uint8_t *)derive_pred, strlen(derive_pred));

        File f; memset(&f, 0, sizeof f);
        f.path = "derived-closure";
        f.witness = wref;
        f.lineage = wref;
        f.has_lineage = 1;
        f.trust = trust;

        lp_vec(Ref) body = {0};
        for (size_t i = 0; i < cands.n; i++) {
            Ref rs, rr, ro;
            if (!ref_from_stored_id(rd, &cands.v[i].subj, &rs) ||
                !ref_from_stored_id(rd, &cands.v[i].rel, &rr) ||
                !ref_from_stored_id(rd, &cands.v[i].obj, &ro))
                continue;
            Ref cp[3] = { rs, rr, ro };
            Ref cl = said_claim(compose(cp, 3, ref_above(cp, 3)));
            if (!lp_id_eq(&cl.id, &cands.v[i].claim_id)) continue;
            cl.outcome = (uint8_t)lp_outcome_of(1.0, &cl.spare);
            cl.position = (uint32_t)(i + 1);
            lp_push(&body, cl);
            Event ev = { .claim = cl.id, .witnessed = cl.id, .score = 1.0f,
                         .enter_rating = 1500.0f, .position = (uint32_t)(i + 1), .kind = EV_CLAIM };
            ev_push(&f.ev, &ev);

            char ch[33], p1h[33], p2h[33];
            lp_id_hex(&cl.id, ch);
            lp_id_hex(&cands.v[i].premise1, p1h);
            lp_id_hex(&cands.v[i].premise2, p2h);
            Ref cr = text_ref(CTX[0], (const uint8_t *)ch, 32);
            Ref p1r = text_ref(CTX[0], (const uint8_t *)p1h, 32);
            Ref p2r = text_ref(CTX[0], (const uint8_t *)p2h, 32);

            Ref d1p[3] = { cr, r_from, p1r };
            Ref d1 = said_claim(compose(d1p, 3, ref_above(d1p, 3)));
            d1.outcome = (uint8_t)lp_outcome_of(1.0, &d1.spare);
            d1.position = (uint32_t)(i + 1);
            lp_push(&body, d1);
            Event ev1 = { .claim = d1.id, .witnessed = d1.id, .score = 1.0f,
                          .enter_rating = 1500.0f, .position = (uint32_t)(i + 1), .kind = EV_CLAIM };
            ev_push(&f.ev, &ev1);

            Ref d2p[3] = { cr, r_from, p2r };
            Ref d2 = said_claim(compose(d2p, 3, ref_above(d2p, 3)));
            d2.outcome = (uint8_t)lp_outcome_of(1.0, &d2.spare);
            d2.position = (uint32_t)(i + 1);
            lp_push(&body, d2);
            Event ev2 = { .claim = d2.id, .witnessed = d2.id, .score = 1.0f,
                          .enter_rating = 1500.0f, .position = (uint32_t)(i + 1), .kind = EV_CLAIM };
            ev_push(&f.ev, &ev2);
            admitted++;
        }

        if (body.n > 0) {
            Ref *tr = lp_alloc((body.n + 1) * sizeof *tr);
            tr[0] = said_metadata(wref);
            for (size_t i = 0; i < body.n; i++) tr[i + 1] = body.v[i];
            Ref trunk = compose(tr, body.n + 1, ref_above(tr, body.n + 1));
            lp_free(tr);
            f.trunk = trunk;
            f.file = trunk;
            f.has_file = 1;
            Fold *fold = fold_new();
            fold_events(fold, &f, 1);
            LoadWitness lw = { .id = trunk.id, .lineage = wref.id, .trust = trust, .has_lineage = 1 };
            LoadStats ls = {0};
            rc = lp_stage_publish_fast(pg, fold, &lw, 1, &f, 1, &ls);
            fold_free(fold);
            if (rc == 0) witness_trunk = trunk.id;
        }
        lp_vec_free(&body);
        free(f.ev.e);
        TABLE_EACH(x) x->keep = 0;
    } else {
        admitted = (int)cands.n;
    }

    if (out_stream) {
        double elapsed = now() - t0;
        char thex[33]; lp_id_hex(&witness_trunk, thex);
        if (as_json) {
            fprintf(out_stream, "{\"witness\":");
            lp_fput_json(out_stream, witness_name);
            fprintf(out_stream, ",\"trust_class\":\"DerivedCalculation\",\"trust\":%.2f,\"dry\":%s,"
                    "\"trunk\":\"%s\",\"anchors\":%zu,\"pivots_pruned\":%d,\"derived\":%d,\"elapsed_s\":%.3f,\"claims\":[",
                    trust, dry ? "true" : "false", thex, nanc, pivots_pruned, admitted, elapsed);
            for (size_t i = 0; i < cands.n; i++) {
                char *st = reader_text(rd, &cands.v[i].subj, 128);
                char *rt = reader_text(rd, &cands.v[i].rel, 128);
                char *ot = reader_text(rd, &cands.v[i].obj, 128);
                char *pt = reader_text(rd, &cands.v[i].pivot, 128);
                char ch[33], p1h[33], p2h[33];
                lp_id_hex(&cands.v[i].claim_id, ch);
                lp_id_hex(&cands.v[i].premise1, p1h);
                lp_id_hex(&cands.v[i].premise2, p2h);
                fprintf(out_stream, "%s{\"claim\":\"%s\",\"subject\":", i ? "," : "", ch);
                lp_fput_json(out_stream, st ? st : "");
                fputs(",\"relation\":", out_stream);
                lp_fput_json(out_stream, rt ? rt : "");
                fputs(",\"object\":", out_stream);
                lp_fput_json(out_stream, ot ? ot : "");
                fputs(",\"pivot\":", out_stream);
                lp_fput_json(out_stream, pt ? pt : "");
                fprintf(out_stream, ",\"law\":%d,\"cross_source\":%s,\"confidence\":%.6f,\"premise1\":\"%s\",\"premise2\":\"%s\"}",
                        cands.v[i].law, cands.v[i].cross_source ? "true" : "false", cands.v[i].conf, p1h, p2h);
                free(st); free(rt); free(ot); free(pt);
            }
            fputs("]}\n", out_stream);
        } else {
            fprintf(out_stream, "laplace deduce   %s   %s   trust=DerivedCalculation(%.2f)   anchors=%zu   pivots_pruned=%d   derived=%d   %.2f s\n",
                    dry ? "dry" : "publish", witness_name, trust, nanc, pivots_pruned, admitted, elapsed);
            for (size_t i = 0; i < cands.n; i++) {
                char *st = reader_text(rd, &cands.v[i].subj, 96);
                char *rt = reader_text(rd, &cands.v[i].rel, 64);
                char *ot = reader_text(rd, &cands.v[i].obj, 96);
                char *pt = reader_text(rd, &cands.v[i].pivot, 96);
                fprintf(out_stream, "  [%s | %s | %s]  via %s  (law=%d conf=%.4f%s)\n",
                        st ? st : "?", rt ? rt : "?", ot ? ot : "?", pt ? pt : "?",
                        cands.v[i].law, cands.v[i].conf, cands.v[i].cross_source ? " cross-source" : "");
                free(st); free(rt); free(ot); free(pt);
            }
        }
    }

    if (trunk_out) *trunk_out = witness_trunk;
    if (emitted_out) *emitted_out = admitted;

    lp_idmap_free(wst.registered_sources); free(wst.owned_witness_scope);
    lp_vec_free(&cands);
    lp_idmap_free(anchor_set);
    lp_text_free(tc);
    reader_free(rd);
    return rc;
}

int cmd_deduce(int argc, char **argv){
    const char *conninfo = laplace_db();
    const char *fw_path = NULL;
    const char *witness = "laplace.derived.closure";
    const InternalCostEnvelope *env = lp_internal_envelope();
    int limit = env->deduce_limit, max_pivot_degree = env->deduce_pivot, max_per_anchor = env->deduce_anchor;
    double min_conf = 0.01;
    int dry = 0, cross_only = 0, as_json = 0;
    int a = opts(argc, argv, (const Opt[]){
        { .flag = "-d", .kind = 's', .at = &conninfo },
        { .flag = "--firmware", .kind = 's', .at = &fw_path },
        { .flag = "--as", .kind = 's', .at = &witness },
        { .flag = "-n", .kind = 'i', .at = &limit },
        { .flag = "--max-pivot-degree", .kind = 'i', .at = &max_pivot_degree },
        { .flag = "--max-per-anchor", .kind = 'i', .at = &max_per_anchor },
        { .flag = "--min-conf", .kind = 'd', .at = &min_conf },
        { .flag = "--cross-source", .kind = 'b', .at = &cross_only },
        { .flag = "--dry", .kind = 'b', .at = &dry },
        { .flag = "--json", .kind = 'b', .at = &as_json },
        { 0 }
    });
    if (a >= argc || limit <= 0 || max_pivot_degree <= 0 || max_per_anchor <= 0) {
        fputs("usage: laplace deduce [-d conninfo] [--firmware fw] [--as witness] [-n limit] [--max-pivot-degree D] [--max-per-anchor K] [--min-conf C] [--cross-source] [--dry] [--json] SEED...\n", stderr);
        return 2;
    }
    tier0_open(NULL);
    table_init();
    ctx_open(1);

    Firmware fw = {0};
    char err[256] = "";
    if (firmware_load_checked(fw_path, FW_PULL, &fw, err, sizeof err) != 0) {
        fprintf(stderr, "laplace deduce: %s\n", err);
        return 2;
    }
    PGconn *pg = dry ? db_read(conninfo) : db_connect(conninfo);
    int rc = lp_program_deduce(pg, &fw, witness, (const char *const *)(argv + a), argc - a,
                               max_pivot_degree, max_per_anchor, limit, min_conf,
                               cross_only, dry, as_json, stdout, NULL, NULL);
    PQfinish(pg);
    return rc;
}
