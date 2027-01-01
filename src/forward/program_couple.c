/* Forward stage COUPLE: indexed container/claim coupling, 4D trajectory shape metrics, continuations, and context. */
#include "program_internal.h"
#include <limits.h>
#include "program_endpoints.h"
#include "program_joint.h"
#include "laplace/geometry.h"
#include <unicode/uchar.h>
#include <omp.h>

/* Each vertex contributes a set of occurrence positions, including repeated
 * input words. Runs affect density but never multiply a membership vote. */
static inline void matching_positions(const State *st, const lp_id *id, Bits *matches){
    const Bits *direct=lp_idmap_lookup(st->occurrence_keys,id);
    const Bits *alternate=st->forms ? lp_idmap_lookup(st->forms,id) : NULL;
    if (!direct && !alternate) return;
    if (direct) bit_union(st->pool, matches, direct);
    if (alternate) bit_union(st->pool, matches, alternate);
}
typedef struct { const State *st; Bits matches; size_t length; } PathSupport;
static bool collect_support(void *ctx, const lp_ewkb_span *span){
    PathSupport *support=ctx;
    for (size_t k=0; k<span->count; k++) {
        double xyzm[4]; lp_id id;
        lp_ewkb_vertex(span,k,xyzm);
        size_t run=lp_m_run(xyzm[3]);
        if (run>SIZE_MAX-support->length) return false;
        support->length+=run;
        if (!run) continue;
        lp_xyz_to_id(xyzm,&id);
        matching_positions(support->st,&id,&support->matches);
    }
    return true;
}

void lp_index_internal_heads(State *st, const Hold *holds, int count){
    if (!st->fw->ninternal_bank || count <= 0) return;
    const lp_highway *hw = lp_highway_map(NULL);
    if (!st->internal_heads) st->internal_heads = lp_idmap_new();
    lp_idmap *pending = lp_idmap_new();
    /* Scoped claims have already passed the caller's authority check.
     * A participant in any tuple slot can become a proposal. Fetch those
     * layouts with the predicate heads when they fit the same request.
     * Traverse packed vertices once, regardless of logical run lengths. */
    lp_idmap *participants = st->rd && st->witness_scoped ? lp_idmap_new() : NULL;
    for (int i = 0; i < count; i++) {
        const Hold *h = &holds[i];
        if (!h->claim || !h->stood || !h->path || h->path_len <= 0) continue;
        lp_path path = lp_path_of(h->path, (size_t)h->path_len);
        lp_claim_parts parts;
        if (!lp_claim_decode(path,&parts)) continue;
        if (participants) {
            for (size_t j=0;j<path.n && lp_idmap_count(participants)<DB_ID_WINDOW;j++) {
                lp_id part=lp_path_id(path,j);
                if (reader_needs_path(st->rd,&part)) lp_idmap_put(participants,&part,NULL);
            }
        }
        if (!parts.has_relation) continue;
        lp_id id=parts.rel;
        if (internal_head(st, &id)) continue;
        if (firmware_internal_bank(st->fw, hw, &id)) lp_idmap_put(st->internal_heads, &id, NULL);
        else if (st->rd && lp_tier0_codepoint(T0, &id) < 0) lp_idmap_put(pending, &id, NULL);
    }
    /* The producer can retain [base, subtype] or [base, ':', subtype].
     * Inspect the ordered children, without splitting or normalizing text. */
    size_t n = lp_idmap_count(pending);
    if (n && participants && lp_idmap_count(participants)<DB_ID_WINDOW)
        for (size_t i=0;i<lp_idmap_count(participants);i++)
            reader_want(st->rd,lp_idmap_key(participants,i));
    lp_idmap_free(participants);
    if (n) reader_prefetch_direct(st->rd, lp_idmap_keys(pending), n);
    for (size_t i = 0; i < n; i++) {
        const lp_id *id = lp_idmap_key(pending, i);
        lp_id parts[4];
        size_t np = reader_parts(st->rd, id, parts, 4);
        if ((np == 2 || (np == 3 && lp_tier0_codepoint(T0, &parts[1]) == ':')) &&
            firmware_internal_bank(st->fw, hw, &parts[0]))
            lp_idmap_put(st->internal_heads, id, NULL);
    }
    lp_idmap_free(pending);
}

static _Thread_local const PGresult *ORD_Q;
static _Thread_local const int *ORD_C;
static _Thread_local int ORD_N;

static int row_cmp(const void *a, const void *b){
    int x = *(const int *)a, y = *(const int *)b;
    for (int k = 0; k < ORD_N; k++) {
        int c = ORD_C[k], lx = PQgetlength(ORD_Q, x, c), ly = PQgetlength(ORD_Q, y, c);
        int d = memcmp(PQgetvalue(ORD_Q, x, c), PQgetvalue(ORD_Q, y, c), (size_t)(lx < ly ? lx : ly));
        if (d) return d;
        if (lx != ly) return lx < ly ? -1 : 1;
    }
    return x < y ? -1 : x > y;
}
static int *rows_in_order(const PGresult *q, const int *cols, int ncols){
    int n = PQntuples(q), *o = malloc(sizeof(int) * (size_t)(n ? n : 1));
    for (int i = 0; i < n; i++) o[i] = i;
    ORD_Q = q; ORD_C = cols; ORD_N = ncols;
    lp_sort(o, (size_t)n, sizeof(int), row_cmp);
    return o;
}

static void head_note(State *st, Cell *x, const lp_id *rel, double conf, const Bits *positions){
    cell_note_head(x,rel);
    if (!st->heads) st->heads = lp_idmap_sized(sizeof(HeadStat));
    bool f; HeadStat *s = lp_idmap_at(st->heads, lp_idmap_put(st->heads, rel, &f));
    if (f) memset(s, 0, sizeof *s);
    s->strands++; s->force += conf;
    bit_union(st->pool,&s->support,positions);
}

void lp_program_context_fill(State *st, int from, int to, const int *at, int nk, const Hold *h, int nh, const int *hub, const lp_id *keys){
    if (!st->ctx_obs) st->ctx_obs = lp_idmap_new();
    if (!st->ctx_all) st->ctx_all = lp_idmap_new();
    lp_idmap *obs = st->ctx_obs; Ids ids = { 0 };
    lp_idmap **km = calloc((size_t)(nk ? nk : 1), sizeof *km);
    int *kn = calloc((size_t)(nk ? nk : 1), sizeof(int));
    for (int i = from; i < to; i++) {
        int k = at[i - from];
        if (k >= 0 && k < nk && !km[k] && !hub[2 * k + 1]) {
            km[k] = lp_idmap_new();
            lp_push(&st->context_maps,km[k]);
        }
    }
    for (int z = 0; z < nh; z++) {
        int k = h[z].src; if (k < 0 || k >= nk || !km[k] || h[z].claim) continue;
        if (lp_is_internal_metadata_path(st->c, h[z].path, (size_t)h[z].path_len)) continue;
        kn[k]++;
        bool once; lp_idmap_put(obs, &h[z].entity, &once);
        size_t nv = lp_path_ids(h[z].path, (size_t)h[z].path_len, NULL, 0);
        lp_vec_reserve(&ids, nv ? nv : 1);
        nv = lp_path_ids(h[z].path, (size_t)h[z].path_len, ids.v, nv);
        lp_idmap *here = lp_idmap_new();
        for (size_t v = 0; v < nv; v++) {
            bool f1; lp_idmap_put(here, &ids.v[v], &f1); if (!f1) continue;
            bool f; (*lp_idmap_value(km[k], lp_idmap_put(km[k], &ids.v[v], &f)))++;
            if (once) (*lp_idmap_value(st->ctx_all, lp_idmap_put(st->ctx_all, &ids.v[v], &f)))++;
        }
        lp_idmap_free(here); if (once) st->ctx_total++;
    }
    for (int i = from; i < to; i++) {
        int k = at[i - from]; if (k < 0) continue;
        if (hub[2 * k + 1]) { st->ctx_hub[i] = hub[2 * k + 1]; continue; }
        st->ctx[i] = km[k]; st->ctx_n[i] = kn[k];
    }
    free(km); free(kn); lp_vec_free(&ids); (void)keys;
}

/* A standing can reach a saturated source both through elected strands
 * and through an explicit firmware up relation. Credit it once per source.
 * The occurrence index still carries all positions for that source. */
bool lp_first_claim_credit(lp_strmap *credited, const lp_id *source, const lp_id *claim){
    lp_id pair[2] = { *source, *claim };
    bool fresh;
    lp_strmap_put(credited, pair, sizeof pair, &fresh);
    return fresh;
}

void couple_ingest_holds(State *st, Field *fd, const Hold *h, int nh, const int *hub, const lp_id *keys, const int *of, int nk, const int *occ_of, int kind){
    const Firmware *fw = st->fw;
    const lp_highway *hw = lp_highway_map(NULL);
    Ids rn = { 0 };
    if (!st->roles_resolved && kind == R_CLAIM && occ_of && nk > 0) {
        int *key_to_occ = lp_alloc(sizeof(int) * (size_t)nk);
        int any_prompt_occ = 0;
        for (int s = 0; s < nk; s++) {
            key_to_occ[s] = -1;
            int o = of[s], occ = occ_of[o];
            if (occ >= 0 && occ < st->nocc) { key_to_occ[s] = occ; any_prompt_occ = 1; }
            else if (occ <= -case_slot_base(st)) {
                int vo = -(occ + case_slot_base(st));
                if (vo >= 0 && vo < st->nocc) { key_to_occ[s] = vo; any_prompt_occ = 1; }
            }
        }
        if (any_prompt_occ)
            lp_program_roles_fallback(st, h, nh, keys, key_to_occ, nk);
        lp_free(key_to_occ);
    }

    int prompt_words = 0, prompt_anchors = 0;
    double c_mean_r = lp_mean_composed_role(st);
    Bits prompt_anc_mask = { 0 }, negative = { 0 };
    for (int j = 0; j < st->nocc; j++) {
        if (st->polarity[j]<0) bit_set(st->pool, &negative,j);
        if (st->composed[j] && st->role[j] > 0.0) {
            prompt_words++;
            if (lp_is_anchor_occ(st, j, c_mean_r)) {
                bit_set(st->pool, &prompt_anc_mask, j);
                prompt_anchors++;
            }
        }
    }

    const int coordinated = kind == R_CLAIM && lp_program_anchors_coordinated(st, hw);
    lp_index_internal_heads(st, h, nh);
    /* Prepare Plane 3 (4D S^3 codepoint Fréchet) + Plane 4 (attested relation
     * definition/synonym) predicate matches once for all distinct claim heads. */
    if (kind == R_CLAIM && nh > 0 && !envelope_hit(st)) {
        lp_idmap *rel_set = lp_idmap_new();
        for (int i = 0; i < nh; i++) {
            if (!h[i].claim || !h[i].stood || !h[i].path || h[i].path_len <= 0) continue;
            lp_path pp = lp_path_of(h[i].path, (size_t)h[i].path_len);
            if (pp.n < 3) continue;
            lp_id rid = lp_path_id(pp, 1);
            if (!internal_head(st, &rid) && lp_idmap_find(st->occurrence_keys, &rid) < 0)
                lp_idmap_put(rel_set, &rid, NULL);
        }
        if (lp_idmap_count(rel_set) > 0)
            lp_program_prepare_predicate_bridge(st, lp_idmap_keys(rel_set), lp_idmap_count(rel_set));
        lp_idmap_free(rel_set);
    }
    const lp_bank *lf_bank = hw ? lp_highway_bank(hw, "lexfile") : NULL;
    const lp_bank *wf_bank = hw ? lp_highway_bank(hw, "wnframe") : NULL;
    /* Compute each prompt word's highest-standing lemma confidence (including
     * self-lemmas [w, lemma, w]) before indexing st->forms so single-witness
     * named-entity class placeholders (e.g. [Holmes, lemma, person]) cannot
     * hijack form matching when a settled consensus lemma already exists. */
    lp_idmap *best_lemma = (kind == R_CLAIM && occ_of && fw->nsense_predicate > 2)
        ? lp_idmap_sized(sizeof(double)) : NULL;
    if (best_lemma) {
        for (int i = 0; i < nh; i++) {
            int s = h[i].src; if (s < 0 || s >= nk || !h[i].claim || !h[i].stood) continue;
            if (h[i].matches <= 0 || !(h[i].r.rating > LP_GLICKO_RATING)) continue;
            if (!hold_passes_fw_filters(fw, &h[i]) || lp_id_eq(&h[i].entity, &st->prompt)) continue;
            if (lp_is_internal_metadata_path(st->c, h[i].path, (size_t)h[i].path_len)) continue;
            path_into(&rn, lp_path_of(h[i].path, (size_t)h[i].path_len));
            if (rn.n != 3 || !lp_id_eq(&rn.v[1], &fw->id.sense_rel[2]) || !head_read(fw, rn.v, 3)) continue;
            if (lp_idmap_find(st->occurrence_keys, &rn.v[0]) < 0) continue;
            double lc = lp_confidence(&h[i].r, fw->k);
            bool fresh = false;
            double *slot = lp_idmap_get(best_lemma, &rn.v[0], &fresh);
            if (fresh || lc > *slot) *slot = lc;
        }
    }
    lp_strmap *rel_deg = lp_strmap_sized(sizeof(int));
    for (int i = 0; i < nh; i++) {
        int s = h[i].src; if (s < 0 || s >= nk || !h[i].claim || !h[i].stood) continue;
        if (!hold_passes_fw_filters(fw, &h[i])) continue;
        if (lp_id_eq(&h[i].entity, &st->prompt)) continue;
        if (lp_is_internal_metadata_path(st->c, h[i].path, (size_t)h[i].path_len)) continue;
        path_into(&rn, lp_path_of(h[i].path, (size_t)h[i].path_len));
        if (rn.n < 2 || lp_ids_is_prose_sequence(rn.v, rn.n) || !head_read(fw, rn.v, rn.n)) continue;
        int other = lp_tuple_other(rn.v, rn.n, &keys[s]);
        if (other < 0 || lp_id_eq(&rn.v[other], &st->prompt) || lp_id_eq(&rn.v[other], &st->handle)) continue;
        lp_id rel = rn.n >= 3 ? rn.v[1] : keys[s];
        /* Index every allowed, directed form claim before visiting observations.
         * A later winning navigation route cannot erase an alternate reading. */
        if (kind == R_CLAIM && occ_of) {
            const double *bl = (best_lemma && rn.n == 3) ? lp_idmap_lookup(best_lemma, &rn.v[0]) : NULL;
            lp_program_note_form_gated(st, &h[i], rn.v, rn.n, bl ? *bl : 0.0);
        }
        uint8_t sr_key[20];
        memcpy(sr_key, &s, 4);
        memcpy(sr_key + 4, rel.b, 16);
        bool fresh = false;
        int *cnt = lp_strmap_get(rel_deg, sr_key, 20, &fresh);
        if (fresh) *cnt = 0;
        (*cnt)++;
    }
    lp_idmap_free(best_lemma);

    typedef struct { lp_id target, subject; } SenseOrder;
    lp_idmap *senses = lp_idmap_sized(sizeof(SenseOrder));
    lp_strmap *credited = fw->nup ? lp_strmap_sized(sizeof(uint8_t)) : NULL;

    for (int i = 0; i < nh; i++) {
        int s = h[i].src; if (s < 0 || s >= nk) continue;
        int o = of[s];
        int raw_occ = occ_of ? occ_of[o] : -1;
        int is_case_var = (raw_occ <= -case_slot_base(st));
        int occ = raw_occ >= 0 ? raw_occ : (is_case_var ? -(raw_occ + case_slot_base(st)) : -1);
        if (occ >= st->nocc) occ = -1;
        int eff_kind = (raw_occ == -2) ? R_DISCOURSE : kind;
        Bits span_sup = { 0 };
        if (occ >= 0) {
            const Bits *positions=lp_idmap_lookup(st->occurrence_keys,keys+s);
            if (positions) span_sup=*positions;
            else bit_set(st->pool,&span_sup,occ);
        } else if (raw_occ != -2) {
            if (raw_occ == -1 && occ_of && lp_id_eq(&keys[s], &st->prompt)) {
                for (int j = 0; j < st->nocc; j++) if (st->composed[j]) bit_set(st->pool, &span_sup, j);
            } else if (raw_occ <= -3 && raw_occ > -case_slot_base(st)) {
                int si = -raw_occ - 3;
                if (si >= 0 && si < st->nspans) span_sup = st->spans[si].support;
            }
        }
        double hop_keep = lp_clamp01(1.0 - fw->lambda);
        double var_scale = (is_case_var && occ >= 0 && st->df_exact[occ] > 0) ? hop_keep : 1.0;
        double pull = lp_cond_series((occ >= 0 && occ < st->nocc) ? st->role[occ] : (eff_kind == R_CLAIM ? 1.0 : hop_keep), var_scale);
        if (lp_id_eq(&h[i].entity, &st->prompt)) continue;
        if (!hold_passes_fw_filters(fw, &h[i])) continue;
        if (lp_is_internal_metadata_path(st->c, h[i].path, (size_t)h[i].path_len)) continue;
        if (h[i].claim) {
            if (!h[i].stood) continue;
            path_into(&rn, lp_path_of(h[i].path, (size_t)h[i].path_len));
            if (rn.n < 2 || lp_ids_is_prose_sequence(rn.v, rn.n)) continue;
            if (!head_read(fw, rn.v, rn.n)) { st->refused++; continue; }
            if (rn.n == 2 && (lp_id_eq(&rn.v[0], &st->handle) || lp_id_eq(&rn.v[1], &st->handle) ||
                              lp_id_eq(&rn.v[0], &st->prompt) || lp_id_eq(&rn.v[1], &st->prompt))) continue;
            int other = lp_tuple_other(rn.v, rn.n, &keys[s]);
            if (other < 0 || lp_id_eq(&rn.v[other], &st->prompt) || lp_id_eq(&rn.v[other], &st->handle)) continue;
            lp_id rel = rn.n >= 3 ? rn.v[1] : keys[s];
            uint8_t sr_key[20];
            memcpy(sr_key, &s, 4);
            memcpy(sr_key + 4, rel.b, 16);
            const int *pdeg = lp_strmap_lookup(rel_deg, sr_key, 20);
            int rdeg = (pdeg && *pdeg > 0) ? *pdeg : 1;
            int flip_occ = 0;
            for (size_t p = 1; p + 1 < rn.n && !flip_occ; p++) flip_occ = is_neg_rel(st, &rn.v[p]);
            double raw_c = lp_confidence(&h[i].r, fw->k);
            double conf = lp_cond_series(raw_c, strand_weight(fw, fw->id.weigh, rn.v, (int)rn.n));
            double eff_pull = pull;
            Bits pred_sup = { 0 }, pred_nsup = { 0 };
            int has_pred_occ = (occ >= 0 || bit_count_and(&span_sup, &span_sup) > 0)
                ? lp_match_prompt_predicate_occ(st, rn.v, rn.n, &pred_sup, &pred_nsup, &eff_pull)
                : 0;
            /* A declared schema property assigns a value to a subject; reading
             * backward from a shared value (e.g. an ISO-639 code homograph like
             * "cat") across thousands of subjects without the property predicate
             * in the prompt is metadata spray, never an answer to the value.
             * Preserve reverse language-name resolution ([code, name, "French"]
             * -> code) needed by program_resolve_lang.c for translation targets. */
            const lp_list *lang_list = hw ? lp_highway_list(hw, "language") : NULL;
            int rev_lang_code = (other == 0 && lang_list && lp_highway_slot(hw, lang_list, &rn.v[0]) >= 0);
            if (!has_pred_occ && other == 0 && rn.n == 3 && !rev_lang_code &&
                lp_property_edge(fw, hw, &rn.v[0], &rel, rn.n, 2, tuple_ids(rn.v, rn.n)) != 0)
                continue;
            int edge_lat_rel = is_lateral_hop_rel(st, &rel);
            double lat_mul = (edge_lat_rel && !has_pred_occ) ? fw->lambda : 1.0;
            double step_g = lp_cond_series(conf, lp_cond_series(lat_mul, eff_pull)) / (double)rdeg;
            /* When keys[s] matched only the relation slot v[1] (e.g. "What is a name?"
             * hitting [soh, name, Aka]), skip unanchored predicate-only triples whose
             * endpoints are completely absent from the prompt so random entities never
             * enter the layer-0 field and bounce back in layer 1. */
            if (rn.n >= 3 && lp_id_eq(&keys[s], &rel)) {
                int any_ep_in_prompt = 0;
                for (size_t p = 0; p < rn.n && !any_ep_in_prompt; p++) {
                    if (p == 1) continue;
                    if (lp_idmap_find(st->occurrence_keys, &rn.v[p]) >= 0) any_ep_in_prompt = 1;
                }
                if (!any_ep_in_prompt) continue;
            }
            if (credited && hub[2 * s] &&
                !lp_first_claim_credit(credited, &keys[s], &h[i].entity)) continue;
            int before = fd->n; Cell *x = cell(fd, &rn.v[other]);
            if (h[i].has_mask && h[i].mask && hw) {
                if (lf_bank) { int lfs = lp_mask_get(h[i].mask, lf_bank); if (lfs >= 0 && lfs < 64) x->lexfile_bits |= (UINT64_C(1) << lfs); }
                if (wf_bank) { int wfs = lp_mask_get(h[i].mask, wf_bank); if (wfs >= 0 && wfs < 64) x->wnframe_bits |= (UINT64_C(1) << wfs); }
            }
            if (hw && (lf_bank || wf_bank)) {
                int32_t bslot = -1;
                const lp_bank *tbk = lp_highway_bank_of(hw, &rn.v[other], &bslot);
                if (tbk && bslot >= 0 && bslot < 64) {
                    Cell *sc_bank = cell_find(fd, &keys[s]);
                    if (sc_bank) {
                        if (tbk == lf_bank) sc_bank->lexfile_bits |= (UINT64_C(1) << bslot);
                        else if (tbk == wf_bank) sc_bank->wnframe_bits |= (UINT64_C(1) << bslot);
                    }
                }
            }
            int is_new = (fd->n > before);
            int first_claim = (!x->has_r && !x->routes[R_CLAIM] && !x->routes[R_LAYER] && !x->routes[R_SCAN] && !x->routes[R_DISCOURSE]);
            int is_sense_edge = (rn.n >= 3 && is_lexical_sense_rel(st, &rel));
            if (is_sense_edge && (size_t)other == rn.n - 1) {
                x->bridge = 1;
                if (fw->order_witness && kind == R_CLAIM) {
                    SenseOrder *order = lp_idmap_get(senses, &h[i].entity, NULL);
                    *order = (SenseOrder){ rn.v[other], rn.v[0] };
                }
            } else if (is_sense_edge && other == 0) {
                x->bridge = 0;
            }
            x->force = lp_cond_parallel(x->force, step_g);
            x->routes[eff_kind]++;
            int edge_lat = ((rn.n == 2) || edge_lat_rel) && !has_pred_occ;
            int prop_edge = lp_property_endpoint(fw, hw, rn.v, &rel, rn.n, other,
                tuple_packed(lp_path_of(h[i].path, (size_t)h[i].path_len)));
            lp_note_onward(x, edge_lat, prop_edge);
            if ((!prop_edge || has_pred_occ) &&
                (!is_sense_edge || (h[i].matches>0 && h[i].r.rating>LP_GLICKO_RATING)))
                note_tuple_evidence(st, x, h[i].entity, keys[s], rel, edge_lat, has_pred_occ, conf, rn.v, rn.n);
            if (is_new || first_claim) x->lateral_hop = edge_lat;
            else if (!edge_lat) x->lateral_hop = 0;
            int recouple_direct = 0;
            if (raw_occ == -2) {
                for (size_t p = 0; p < rn.n; p++) {
                    if (lp_id_eq(&rn.v[p], &keys[s])) continue;
                    /* History can point to a repeated or negated occurrence.
                     * Intersect the exact posting independently of alternate
                     * forms and positive-only evidence. */
                    const WitnessPositions *entry=lp_idmap_lookup(st->witness_positions,rn.v+p);
                    if (entry) bit_union(st->pool,&span_sup,&entry->exact_positions);
                    const Cell *pc = cell_find(fd, &rn.v[p]);
                    if (pc) bit_union(st->pool,&span_sup,&pc->support);
                }
                bit_intersect(st->pool,&span_sup,&st->open);
                recouple_direct=bit_any(&span_sup);
                /* A recoupled edge with no prompt intersection is still
                 * navigable. Salience cannot supply the missing occurrence. */
            }
            int direct=!edge_lat && (raw_occ != -2 || recouple_direct);
            Bits no_neg = {0};
            const Bits *eff_neg = internal_head(st, &rel) ? &no_neg : &negative;
            lp_route_positions(st,x,span_sup,eff_neg,flip_occ,direct);
            if (has_pred_occ) {
                if (flip_occ) {
                    bit_union(st->pool, &x->support, &pred_nsup);
                    bit_union(st->pool, &x->direct_support, &pred_nsup);
                    bit_union(st->pool, &x->neg_support, &pred_sup);
                } else {
                    bit_union(st->pool, &x->support, &pred_sup);
                    bit_union(st->pool, &x->direct_support, &pred_sup);
                    bit_union(st->pool, &x->neg_support, &pred_nsup);
                    if (!edge_lat && (!prop_edge || has_pred_occ)) {
                        Bits comb = span_sup;
                        bit_union(st->pool, &comb, &pred_sup);
                        retain_tuple_support(st, x, h[i].entity, 1, conf, comb);
                    }
                }
            }
            if (eff_pull > 0.0 && !edge_lat) head_note(st, x, &rel, step_g, &span_sup);
            if (!x->has_r || has_pred_occ || conf > lp_confidence(&x->r, fw->k)) {
                x->r = h[i].r; x->has_r = 1; x->via = keys[s]; x->rel = rel; x->claim_id = h[i].entity;
            }
            if (raw_c > x->chain_conf) x->chain_conf = raw_c;

            double arg_g = rn.n > 2 ? (step_g / (double)(rn.n - 2)) : step_g;
            for (size_t p = 0; p < rn.n; p++) {
                if ((int)p == other || p == 1 || lp_id_eq(&rn.v[p], &keys[s]) || lp_id_eq(&rn.v[p], &st->prompt)) continue;
                if (hw && lp_highway_bank_of(hw, &rn.v[p], NULL)) continue;
                Cell *xa = cell(fd, &rn.v[p]);
                xa->force = lp_cond_parallel(xa->force, arg_g); xa->routes[eff_kind]++;
                lp_route_positions(st,xa,span_sup,eff_neg,flip_occ,direct);
                if (has_pred_occ) {
                    bit_union(st->pool, &xa->support, &pred_sup);
                    if (!edge_lat) bit_union(st->pool, &xa->direct_support, &pred_sup);
                    bit_union(st->pool, &xa->neg_support, &pred_nsup);
                }
                int prop_xa = lp_property_edge(fw, hw, rn.v, &rel, rn.n, (int)p, tuple_ids(rn.v, rn.n));
                lp_note_onward(xa, edge_lat, prop_xa);
                if ((!prop_xa || has_pred_occ) &&
                    (!is_sense_edge || (h[i].matches>0 && h[i].r.rating>LP_GLICKO_RATING)))
                    note_tuple_evidence(st, xa, h[i].entity, keys[s], rel, edge_lat, has_pred_occ, conf, rn.v, rn.n);
                if (!xa->has_r || conf > lp_confidence(&xa->r, fw->k)) {
                    xa->r = h[i].r; xa->has_r = 1; xa->via = keys[s]; xa->rel = rel; xa->claim_id = h[i].entity;
                }
                if (raw_c > xa->chain_conf) xa->chain_conf = raw_c;
            }
        } else {
            Bits obs_sup = { 0 }, obs_nsup = { 0 };
            PathSupport scan={.st=st,.matches=span_sup};
            if (!lp_ewkb_visit(h[i].path,(size_t)h[i].path_len,collect_support,&scan,NULL)) {
                st->path_error=1;
                continue;
            }
            size_t nv=scan.length;
            for (int w=0; w<position_words(st); w++) {
                bit_write(st->pool, &obs_sup, w, bit_word(&obs_sup, w) | (bit_word(&scan.matches, w)&~bit_word(&negative, w)));
                bit_write(st->pool, &obs_nsup, w, bit_word(&obs_nsup, w) | (bit_word(&scan.matches, w)&bit_word(&negative, w)));
            }
            int obs_anchors = prompt_anchors > 0
                ? (bit_count_and(&obs_sup, &prompt_anc_mask) + bit_count_and(&obs_nsup, &prompt_anc_mask))
                : (bit_count_and(&obs_sup, &obs_sup) + bit_count_and(&obs_nsup, &obs_nsup));
            int joint_obs = (obs_anchors >= 2);
            if ((prompt_anchors >= 2 ? prompt_anchors : prompt_words) >= 2 && !joint_obs) continue;
            if (!joint_obs && !fw->multi_tier) continue;
            int is_coord = joint_obs && coordinated;
            int before_obs = fd->n;
            Cell *x = cell(fd, &h[i].entity);
            int is_new_obs = (fd->n > before_obs);
            x->segment = 1; x->tier = h[i].tier;
            x->routes[R_CONTAIN]++;
            if (is_new_obs && (!joint_obs || is_coord)) x->lateral_hop = 1;
            else if (joint_obs && !is_coord) { x->lateral_hop = 0; x->onward=ROUTE_OPEN; }
            size_t plen = nv > 0 ? nv : (size_t)(obs_anchors > 0 ? obs_anchors : 1);
            double density = lp_clamp01((double)obs_anchors / (double)plen);
            double obs_g = lp_cond_series((joint_obs && !is_coord) ? 1.0 : fw->lambda, lp_cond_series(pull, density));
            x->force = lp_cond_parallel(x->force, obs_g);
            bit_union(st->pool, &x->support, &obs_sup);
            bit_union(st->pool, &x->neg_support, &obs_nsup);
            if (joint_obs && !is_coord) bit_union(st->pool, &x->direct_support, &obs_sup);
        }
    }

    if (fw->nup) {
        size_t nf = st->forms && kind == R_CLAIM ? lp_idmap_count(st->forms) : 0;
        size_t capacity = (size_t)nk + nf;
        lp_id *hk = malloc(capacity*sizeof *hk);
        int *hof = malloc(capacity*sizeof *hof), nhk = 0;
        for (int k = 0; k < nk; k++) {
            if (hub[2 * k] == LP_INPUT_SATURATED && lp_tier0_codepoint(T0, &keys[k]) < 0) {
                hk[nhk] = keys[k];
                hof[nhk++] = of[k];
            }
        }
        /* The same firmware up operation must reach senses of witnessed
         * forms even if the surface spelling has no direct lexicalization. */
        int hubs = nhk;
        for (size_t k = 0; k < nf; k++) {
            const lp_id *id = lp_idmap_key(st->forms,k);
            const Bits *support = lp_idmap_at(st->forms,k);
            if (!bit_count_and(support,&prompt_anc_mask)) continue;
            int present = 0;
            for (int j = 0; j < nk; j++) if (lp_id_eq(&keys[j],id)) { present = 1; break; }
            if (!present) hk[nhk++] = *id;
        }
        for (int u = 0; u < fw->nup && nhk && require_probes(st,1); u++) {
            int n2 = 0;
            Hold *h2 = holds_relations_scoped(st->pg, hk, nhk, &fw->id.up[u],
                st->witness_scope, st->nwitness_scope, st->witness_scoped, &n2);
            st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)n2;
            lp_index_internal_heads(st, h2, n2);
            for (int i = 0; i < n2; i++) {
                int s = h2[i].src; if (s < 0 || s >= nhk || !h2[i].claim || !h2[i].stood) continue;
                int raw_occ = s < hubs && occ_of ? occ_of[hof[s]] : -1;
                int occ = raw_occ, is_case_var = 0;
                Bits span_sup = { 0 };
                if (s >= hubs) {
                    span_sup = *(Bits *)lp_idmap_lookup(st->forms,&hk[s]);
                } else if (raw_occ == -1 && lp_id_eq(&hk[s],&st->prompt)) {
                    const WitnessPositions *root=lp_idmap_lookup(st->witness_positions,&hk[s]);
                    if (root) span_sup=root->span;
                } else if (raw_occ <= -case_slot_base(st)) { occ = -raw_occ - case_slot_base(st); is_case_var = 1; }
                else if (raw_occ <= -3 && raw_occ > -case_slot_base(st)) {
                    int si = -raw_occ - 3;
                    if (si >= 0 && si < st->nspans) span_sup = st->spans[si].support;
                    occ = -1;
                }
                int eff_kind = (raw_occ == -2) ? R_DISCOURSE : kind;
                double hop_keep = lp_clamp01(1.0 - fw->lambda);
                double var_scale = (is_case_var && occ >= 0 && st->df_exact[occ] > 0) ? hop_keep : 1.0;
                double pull = lp_cond_series((occ >= 0 && occ < st->nocc) ? st->role[occ] : (eff_kind == R_CLAIM ? 1.0 : hop_keep), var_scale);
                path_into(&rn, lp_path_of(h2[i].path, (size_t)h2[i].path_len));
                if (rn.n < 2 || lp_ids_is_prose_sequence(rn.v, rn.n) || !head_read(fw, rn.v, rn.n)) continue;
                if (rn.n == 2 && (lp_id_eq(&rn.v[0], &st->handle) || lp_id_eq(&rn.v[1], &st->prompt))) continue;
                int other = lp_tuple_other(rn.v, rn.n, &hk[s]); if (other < 0) continue;
                if (!lp_first_claim_credit(credited, &hk[s], &h2[i].entity)) continue;
                lp_rating rt = h2[i].r; lp_id rel = rn.n >= 3 ? rn.v[1] : hk[s];
                double raw_c = lp_confidence(&rt, fw->k);
                double conf = lp_cond_series(raw_c, strand_weight(fw, fw->id.weigh, rn.v, (int)rn.n));
                double step_g = lp_cond_series(conf, pull) / (double)(n2 > 0 ? n2 : 1);
                Cell *x = cell(fd, &rn.v[other]);
                int is_sense_edge = (rn.n >= 3 && is_lexical_sense_rel(st, &rel));
                if (is_sense_edge && (size_t)other == rn.n - 1) {
                    x->bridge = 1;
                    if (fw->order_witness && kind == R_CLAIM) {
                        SenseOrder *order = lp_idmap_get(senses, &h2[i].entity, NULL);
                        *order = (SenseOrder){ rn.v[other], rn.v[0] };
                    }
                } else if (is_sense_edge && other == 0) {
                    x->bridge = 0;
                }
                x->force = lp_cond_parallel(x->force, step_g); x->routes[eff_kind]++;
                int edge_lat = (rn.n == 2) || is_lateral_hop_rel(st, &rel);
                lp_note_onward(x,edge_lat,lp_property_endpoint(fw,hw,hk+s,&rel,rn.n,other,
                    tuple_packed(lp_path_of(h2[i].path,(size_t)h2[i].path_len))));
                if (!is_sense_edge || (h2[i].matches>0 && rt.rating>LP_GLICKO_RATING))
                    note_tuple_evidence(st, x, h2[i].entity, hk[s], rel, edge_lat, 0, conf, rn.v, rn.n);
                if (occ >= 0) {
                    const Bits *positions=lp_idmap_lookup(st->occurrence_keys,hk+s);
                    if (positions) span_sup=*positions;
                    else bit_set(st->pool,&span_sup,occ);
                }
                lp_route_positions(st,x,span_sup,&negative,is_neg_rel(st,&rel),s<hubs && !edge_lat);
                if (pull > 0.0) head_note(st, x, &rel, step_g, &span_sup);
                if (!x->has_r || conf > lp_confidence(&x->r, fw->k)) { x->r = rt; x->has_r = 1; x->via = hk[s]; x->rel = rel; x->claim_id = h2[i].entity; }
                if (raw_c > x->chain_conf) x->chain_conf = raw_c;
            }
            holds_free(h2, n2);
        }
        lp_strmap_free(credited);
        free(hk); free(hof);
    }

    int nsense = (int)lp_idmap_count(senses);
    if (fw->order_witness && nsense >= 1 && st->pg && require_probes(st,1)) {
        Claim *sc = lp_zalloc(sizeof *sc * (size_t)nsense);
        for (int k = 0; k < nsense; k++) {
            SenseOrder *order = lp_idmap_at(senses, (size_t)k);
            sc[k].id = *lp_idmap_key(senses, (size_t)k);
            sc[k].part = &order->subject;
            sc[k].np = 1;
        }
        /* One attestation read. Only unresolved ordinals need a second
         * holder read, so a single remaining probe can still suffice. */
        int reads=claim_position_reads(st->pg,sc,nsense,can_spend_probes(st,2));
        st->trips+=reads<0 ? 1 : reads;
        st->work.db_probes+=reads<0 ? 1 : reads;
        if (reads<0) {
            st->work.truncated=1;
            st->work.exhausted_reason=LP_LIMIT_DB_PROBES;
        }
        for (int k = 0; reads>0 && k < nsense; k++) {
            if (sc[k].position > 0) {
                Cell *sx = cell_find(fd, &((SenseOrder *)lp_idmap_at(senses, (size_t)k))->target);
                if (sx) {
                    if (!sx->best_pos || (uint64_t)sc[k].position < sx->best_pos) sx->best_pos = sc[k].position;
                    if (sc[k].position > 1) {
                        double pdecay = 1.0 / (double)sc[k].position;
                        sx->force = lp_cond_series(sx->force, pdecay);
                        sx->chain_conf = lp_cond_series(sx->chain_conf, pdecay);
                    }
                }
            }
        }
        lp_free(sc);
    }
    lp_idmap_free(senses);
    lp_strmap_free(rel_deg);
    lp_vec_free(&rn);

    if (kind == R_CLAIM && occ_of && nk > 0) {
        int *at=lp_alloc((size_t)st->nocc*sizeof *at); for (int i = 0; i < st->nocc; i++) at[i] = -1;
        lp_idmap *index = lp_idmap_sized(sizeof(int));
        for (int k = nk-1; k >= 0; k--) *(int *)lp_idmap_get(index, &keys[k], NULL) = k;
        for (int i = 0; i < st->nocc; i++) {
            if (!st->composed[i] || st->role[i] <= 0.0) continue;
            const int *k = lp_idmap_lookup(index, &st->occ[i]);
            if (!k && st->has_occ_lower[i]) k = lp_idmap_lookup(index, &st->occ_lower[i]);
            if (k) at[i] = *k;
        }
        lp_idmap_free(index);
        lp_program_context_fill(st, 0, st->nocc, at, nk, h, nh, hub, keys);
        lp_free(at);
        walk_seed_holds(st, keys, nk, h, nh, hub);
    }
}

/* SQL applies these before ranking. A filtered witness or prompt must
 * not consume a slot. NULL means unrestricted, an empty scope admits none. */
PGresult *lp_program_couple_query(State *st, const lp_id *ids, int n, int keep, CoupleProjection projection){
    if (!n || (st->witness_scoped && st->nwitness_scope<=0) || !require_probes(st,1)) return NULL;
    const Firmware *fw=st->fw;
    Args args={0};
    arg_ids(&args,ids,(size_t)n);
    arg_i64(&args,(int64_t)fw->fan);
    arg_ids(&args,fw->id.refuse,(size_t)fw->nrefuse_predicate);
    arg_i16(&args,(int16_t)(keep>0 ? fw->shape : -1));
    arg_f64_bin(&args,fw->shape_n);
    arg_i32(&args,keep);
    if (st->witness_scoped) arg_ids(&args,st->witness_scope,(size_t)st->nwitness_scope);
    else arg_null(&args);
    arg_f64_bin(&args,fw->k);
    arg_id(&args,&st->prompt);
    LpFormFilter form=program_form(fw);
    lp_mask256 required=fw->id.require_mask_bits;
    if (projection==COUPLE_STRANDS) {
        lp_mask256_set_bit(&required,LP_KIND_CLAIM);
        form.required=&required;
    }
    arg_form_bounds(&args,form,true);
    PGresult *rows=call_st(st,projection==COUPLE_SCAN ? LP_SQL_COUPLE_SCAN : LP_SQL_COUPLE,&args);
    args_free(&args);
    return rows;
}

/* Decode only the supplied ordered tuple. Reconstructing it from a
 * peer and relation would lose direction, repeat positions and qualifiers. */
static bool strand_tuple(PGresult *rows,int r,const lp_id *key,Ids *tuple,lp_id *claim){
    const uint8_t *wire=(const uint8_t *)PQgetvalue(rows,r,10);
    size_t size=(size_t)PQgetlength(rows,r,10);
    size_t count=lp_pg_ids_read(wire,size,NULL,0);
    if (col_i16(rows,r,2)!=0 || count<2 || count>INT_MAX || size!=20+20*count ||
        lp_be(wire+12,4)!=count) return false;
    lp_vec_reserve(tuple,count);
    tuple->n=lp_pg_ids_read(wire,size,tuple->v,count);
    int other=lp_tuple_other(tuple->v,count,key);
    if (other<0 || !lp_id_eq(col_id(rows,r,0),tuple->v+other) ||
        !lp_id_eq(col_id(rows,r,6),key)) return false;
    lp_id_compose(tuple->v,count,claim);
    return true;
}

/* A contextual role contributes to a witnessed binding, not a second,
 * independent search frontier. Use firmware anchor eligibility, never a
 * frequency threshold. Leave positions intact for spans, joint paths,
 * role evidence, and exact interior-predicate recovery at LAYER. An
 * independent reading at ANY occurrence keeps the entire key active. */
void lp_program_prepare_sources(const State *st,const lp_id *keys,int n,int *hub,LpInputSource source){
    if (n<=0) return;
    /* Packed-span additions can occupy newly allocated memory. The
     * output flags for this batch never inherit an earlier projection. */
    memset(hub,0,(size_t)n*2*sizeof *hub);
    if (source!=LP_SOURCE_PROMPT || !st->df_ready || !st->occurrence_keys || !st->witness_positions) return;
    Bits context={0},content={0};
    for (int begin=0;begin<st->nocc;) {
        int end=begin;
        bool anchor=false;
        while (end<st->nocc && st->sentence[end]==st->sentence[begin]) {
            int j=end++;
            if (!st->composed[j]) continue;
            bit_set(st->pool,&content,j);
            if (bit_test(&st->open,j) && st->polarity[j]>=0 &&
                (st->oov_occ[j] || lp_independent_anchor_occ(st,j))) anchor=true;
        }
        if (anchor) for (int j=begin;j<end;j++) {
            if (!st->composed[j] || !bit_test(&st->open,j) || st->polarity[j]<0 ||
                st->oov_occ[j] || lp_independent_anchor_occ(st,j) || !(st->role[j]>0.0)) continue;
            /* A confidence tie deliberately clears the unique proof. It
             * can require an intersection with an independent anchor
             * without asking for every container of the uncertain word.
             * With no independent anchor every reading stays active. */
            if (st->roles_resolved || (st->role_confidence[j]>0.0 &&
                (st->role_tied[j]>0.0 || !lp_id_eq(&st->role_claim[j],&(lp_id){{0}}))))
                bit_set(st->pool,&context,j);
        }
        begin=end;
    }
    if (!bit_any(&context)) return;
    lp_idmap *history=st->disc.n ? lp_idmap_new() : NULL;
    for (size_t j=0;j<st->disc.n;j++) lp_idmap_put(history,&st->disc.v[j],NULL);
    for (int i=0;i<n;i++) {
        if (lp_id_eq(keys+i,&st->prompt) || (history && lp_idmap_find(history,keys+i)>=0)) continue;
        const WitnessPositions *w=lp_idmap_lookup(st->witness_positions,keys+i);
        const Bits *direct=lp_idmap_lookup(st->occurrence_keys,keys+i);
        Bits covered=direct ? *direct : (Bits){0};
        if (w) {
            bit_union(st->pool,&covered,&w->positions);
            bit_union(st->pool,&covered,&w->span);
        }
        /* Structural positions belong to identity. Only composed
         * occurrences decide whether this whole key is contextual. */
        bit_intersect(st->pool,&covered,&content);
        if (!bit_any(&covered) || bit_count_and(&covered,&covered)!=bit_count_and(&covered,&context)) continue;
        hub[2*i]=hub[2*i+1]=LP_INPUT_CONTEXT;
    }
    lp_idmap_free(history);
}

/* When an intact observation has no second position, join its permitted
 * reading predicates before ranking. Preserve the full role and qualifier
 * paths, scope, form and standing. The source remains saturated for any
 * later obligation that names another predicate. */
static void standalone_strands(State *st,ForwardHolders *out,const lp_id *key,int origin){
    lp_idmap *middle=lp_idmap_new();
    firmware_standalone_predicates(st->fw,middle);
    EndpointRows rows=read_filtered_endpoints(st,key,1,lp_idmap_keys(middle),(int)lp_idmap_count(middle));
    lp_idmap_free(middle);
    if (rows.n>INT_MAX-out->n) st->path_error=1;
    else if (rows.n) {
        out->rows=lp_realloc(out->rows,(size_t)(out->n+rows.n)*sizeof *out->rows);
        for (int j=0;j<rows.n;j++) {
            Hold row=rows.rows[j];
            row.src=origin;
            out->rows[out->n++]=row;
        }
        lp_push(&out->elected,rows.owner);
        rows.owner=NULL;
        if (out->n>1) lp_sort(out->rows,(size_t)out->n,sizeof *out->rows,hold_order);
    }
    release_endpoint_rows(&rows);
}

/* Never expand a saturated component into an independent claim star.
 * Joint paths and predicate intersections carry its obligations. Only
 * the intact prompt itself can require standalone strand election. */
ForwardHolders lp_program_inputs(State *st,const lp_id *keys,int n,int *hub,int kinds,LpInputSource source){
    lp_program_prepare_sources(st,keys,n,hub,source);
    if (n<=0) return (ForwardHolders){0};
    Ids origins={0};
    lp_vec(int) ordinal={0};
    for (int i=0;i<n;i++) if (hub[2*i]!=LP_INPUT_CONTEXT) {
        lp_push(&origins,keys[i]);
        lp_push(&ordinal,i);
    }
    if (lp_program_cli_times && st->trace_out)
        fprintf(st->trace_out,"[TIME] holder inputs=%d contextual=%zu scope=%d\n",
            n,(size_t)n-origins.n,st->witness_scoped?st->nwitness_scope:-1);
    if (!origins.n) return (ForwardHolders){0};
    if ((st->witness_scoped && (!st->witness_scope || st->nwitness_scope<=0)) || !require_probes(st,1)) {
        for (size_t i=0;i<ordinal.n;i++)
            hub[2*ordinal.v[i]]=hub[2*ordinal.v[i]+1]=LP_INPUT_UNPROBED;
        lp_vec_free(&origins); lp_vec_free(&ordinal);
        return (ForwardHolders){0};
    }
    const Firmware *fw=st->fw;
    LpFormFilter form=program_form(fw);
    int *flags=lp_zalloc(2*origins.n*sizeof *flags);
    ForwardHolders out=forward_holders(st->pg,origins.v,(int)origins.n,fw->fan,
        st->witness_scope,st->nwitness_scope,st->witness_scoped,flags,kinds,form);
    for (size_t i=0;i<origins.n;i++)
        memcpy(hub+2*ordinal.v[i],flags+2*i,2*sizeof *flags);
    for (int r=0;r<out.n;r++) out.rows[r].src=ordinal.v[out.rows[r].src];
    lp_free(flags); lp_vec_free(&origins); lp_vec_free(&ordinal);
    if (!out.owner) return out;
    st->trips++; st->work.db_probes++;
    st->work.rows_scanned+=(uint64_t)PQntuples(out.owner);
    if (!(kinds&1) || source!=LP_SOURCE_PROMPT) return out;
    int origin=-1;
    for (int i=0;i<n;i++) if (hub[2*i]==LP_INPUT_SATURATED && lp_id_eq(keys+i,&st->prompt)) {
        origin=i;
        break;
    }
    if (origin<0) return out;
    if (fw->standalone_readings && st->nocc==1) {
        standalone_strands(st,&out,keys+origin,origin);
        return out;
    }
    Ids tuple={0},elected={0};
    PGresult *rows=lp_program_couple_query(st,keys+origin,1,0,COUPLE_STRANDS);
    if (rows) {
        for (int r=0;r<PQntuples(rows);r++) {
            lp_id claim;
            if (col_i32(rows,r,1)!=1 || !strand_tuple(rows,r,keys+origin,&tuple,&claim)) {
                st->path_error=1;
                break;
            }
            lp_push(&elected,claim);
        }
        PQclear(rows);
    }
    for (size_t from=0;from<elected.n && !st->path_error && require_probes(st,1);) {
        size_t len=elected.n-from;
        if (len>DB_ID_WINDOW) len=DB_ID_WINDOW;
        ForwardHolders batch=elected_holders(st->pg,elected.v+from,(int)len,
            st->witness_scope,st->nwitness_scope,st->witness_scoped,form);
        st->trips++; st->work.db_probes++; st->work.rows_scanned+=(uint64_t)batch.n;
        if (!batch.owner || batch.n>INT_MAX-out.n) {
            st->path_error=1;
            forward_holders_free(&batch);
            break;
        }
        out.rows=lp_realloc(out.rows,(size_t)(out.n+batch.n)*sizeof *out.rows);
        uint8_t *found=lp_zalloc(len);
        for (int j=0;j<batch.n;j++) {
            Hold h=batch.rows[j];
            if (!h.stood || !h.has_mask || !(h.mask&(UINT64_C(1)<<LP_KIND_CLAIM)) ||
                !hold_passes_fw_filters(fw,&h)) continue;
            found[h.src]=1;
            h.src=origin;
            out.rows[out.n++]=h;
        }
        if (memchr(found,0,len)) st->path_error=1;
        lp_free(found);
        lp_push(&out.elected,batch.owner);
        lp_free(batch.rows);
        from+=len;
    }
    if (out.n>1) lp_sort(out.rows,(size_t)out.n,sizeof *out.rows,hold_order);
    lp_vec_free(&elected); lp_vec_free(&tuple);
    return out;
}

int couple(State *st, Field *fd, const lp_id *ids, int n, const int *occ_of, int kind, Curve *near, int keep){
    PGresult *q=lp_program_couple_query(st,ids,n,keep,COUPLE_ALL);
    if (!q) return 0;
    const Firmware *fw=st->fw;
    Ids tuple={0};
    int nn=0;
    static const int OC[] = { 2, 1, 9, 0, 6, 7, 10 };
    int *ord = rows_in_order(q, OC, (int)(sizeof OC/sizeof *OC));
    double hop_keep = lp_clamp01(1.0 - fw->lambda);
    for (int r_ = 0; r_ < PQntuples(q); r_++) {
        int r = ord[r_]; const lp_id *id = col_id(q, r, 0); int o = col_i32(q, r, 1) - 1, route = col_i16(q, r, 2);
        if (lp_id_eq(id, &st->prompt)) continue;
        int occ = o >= 0 && o < n && occ_of ? occ_of[o] : -1;
        double pull = occ >= 0 && occ < st->nocc ? st->role[occ] : kind == R_CLAIM ? 1.0 : hop_keep;
        if (route == 2) {
            if (nn < keep) {
                Curve *c = &near[nn++]; c->id = *id; c->d = col_f64(q, r, 9);
                const uint8_t *v = (const uint8_t *)PQgetvalue(q, r, 10); size_t vl = (size_t)PQgetlength(q, r, 10), na = lp_pg_ids_read(v, vl, NULL, 0);
                c->v = malloc(sizeof(lp_id) * (na ? na : 1)); c->nv = (int)lp_pg_ids_read(v, vl, c->v, na);
            }
            continue;
        }
        if (o<0 || o>=n) { st->path_error=1; break; }
        if (route == 1) {
            Cell *x=cell(fd,id);
            x->segment = 1; x->tier = col_i16(q, r, 8);
            x->force = lp_cond_parallel(x->force, lp_cond_series(fw->lambda, pull));
            x->routes[R_CONTAIN]++;
            if (occ >= 0) bit_set(st->pool, &x->support, occ);
            continue;
        }
        lp_id claim;
        if (!strand_tuple(q,r,ids+o,&tuple,&claim)) { st->path_error=1; break; }
        size_t count=tuple.n;
        if (!head_read(fw,tuple.v,count)) { st->refused++; continue; }
        lp_rating rt=col_rating(q,r,3);
        double conf=lp_cond_series(lp_confidence(&rt,fw->k),strand_weight(fw,fw->id.weigh,tuple.v,(int)count));
        Cell *x=cell(fd,id);
        x->force = lp_cond_parallel(x->force, lp_cond_series(conf, pull));
        x->routes[kind]++; if (occ >= 0) bit_set(st->pool, &x->support, occ);
        if (!x->has_r || conf > lp_confidence(&x->r, fw->k)) {
            x->claim_id=claim;
            x->r=rt; x->has_r=1; x->via=ids[o]; x->rel=*col_id(q,r,7);
        }
    }
    lp_vec_free(&tuple);
    PQclear(q); free(ord);
    return nn;
}


typedef struct { lp_id id; int count; double attn, score; Bits sup; } TrajectoryCandidate;
static int trajectory_order(const void *left,const void *right){
    const TrajectoryCandidate *a=left,*b=right;
    if (a->score!=b->score) return a->score>b->score ? -1 : 1;
    if (a->attn!=b->attn) return a->attn>b->attn ? -1 : 1;
    return memcmp(a->id.b,b->id.b,sizeof a->id.b);
}

typedef struct { int ordinal; double weight; } WeightedAnchor;
static int anchor_priority(const void *left,const void *right){
    const WeightedAnchor *a=left,*b=right;
    if (a->weight!=b->weight) return a->weight>b->weight ? -1 : 1;
    return (a->ordinal>b->ordinal)-(a->ordinal<b->ordinal);
}
void lp_program_couple_joint_anchors(State *st, Field *fd,
                                    lp_idmap *probed, const int *hub, const Hold *rows, int nrows){
    const Firmware *fw = st->fw;
    double mean_anc_r = lp_mean_composed_role(st);
    int nanc=0;
    lp_idmap *seen=lp_idmap_new();
    WeightedAnchor *anchors=lp_alloc((size_t)st->nocc*sizeof *anchors);
    for (int i=0;i<st->nocc;i++) {
        if (!st->composed[i] || st->role[i]<=0.0 || !lp_is_anchor_occ(st,i,mean_anc_r)) continue;
        bool fresh;
        lp_idmap_put(seen,&st->occ[i],&fresh);
        if (fresh) anchors[nanc++]=(WeightedAnchor){i,st->role[i]*(st->salience[i]>0.0?st->salience[i]:1e-6)};
    }
    lp_idmap_free(seen);
    if (nanc<2 || (nanc==2 && lp_program_prompt_anchors_coordinated(st,lp_highway_map(NULL),
                    anchors[0].ordinal,anchors[1].ordinal))) {
        lp_free(anchors); return;
    }
    lp_sort(anchors,(size_t)nanc,sizeof *anchors,anchor_priority);
    lp_idmap *rank=lp_idmap_sized(sizeof(const Hold *));
    for (int i=0;i<nanc;i++) lp_idmap_put(rank,&st->occ[anchors[i].ordinal],NULL);
    JointPaths joint={0};
    lp_joint_paths(st,&joint,rank,probed,hub,rows,nrows);
    lp_idmap_free(rank);

    typedef struct { int count, best_sup_hits; size_t last_r; double attn, best_sup_w; Bits sup; lp_id paths[2]; } TrajVote;
    lp_idmap *voted_paths = lp_idmap_new();
    lp_idmap *word_atoms = lp_idmap_new();
    lp_idmap *vmap = lp_idmap_sized(sizeof(TrajVote));
    Ids prn = { 0 };
    size_t vote_seq = 0;
    for (size_t s=0;s<joint.slices.n;s++) {
        const JointSlice *slice=joint.slices.v+s;
        const Hold *path=slice->path;
        path_into(&prn,lp_path_of(path->path,(size_t)path->path_len));
        int piv_occ=anchors[slice->pivot].ordinal;
        int predicate=slice->predicate;
        double sc=0;
        int struct_claim = path->claim && !lp_ids_is_prose_sequence(prn.v, prn.n);
        if (struct_claim) {
            sc = lp_cond_series(lp_confidence(&path->r, fw->k), strand_weight(fw, fw->id.weigh, prn.v, (int)prn.n));
        }
        for (size_t j=slice->start;j<slice->end;j++,vote_seq++) {
            int p_occ=anchors[joint.ranks.v[j]].ordinal;
            if (struct_claim) {
                double pair_pull = lp_cond_parallel(st->role[piv_occ], st->role[p_occ]);
                for (size_t p = 0; p < prn.n; p++) {
                    if (p == 1 || lp_id_eq(&prn.v[p], &st->occ[piv_occ]) || lp_id_eq(&prn.v[p], &st->occ[p_occ]) || lp_id_eq(&prn.v[p], &st->prompt)) continue;
                    Cell *x = cell(fd, &prn.v[p]);
                    x->layer = 0; x->lateral_hop = 0; x->onward=ROUTE_OPEN;
                    x->force = lp_cond_parallel(x->force, lp_cond_series(sc, pair_pull));
                    note_tuple_evidence(st, x, path->entity, st->occ[piv_occ], prn.v[1], 0, predicate, sc, prn.v, prn.n);
                    x->routes[R_CLAIM]++;
                    bit_set(st->pool, &x->support, piv_occ); bit_set(st->pool, &x->support, p_occ);
                    bit_set(st->pool, &x->direct_support, piv_occ); bit_set(st->pool, &x->direct_support, p_occ);
                    if (!x->has_r || sc > lp_confidence(&x->r, fw->k)) {
                        x->r = path->r; x->has_r = 1; x->rel = prn.v[1]; x->via = st->occ[piv_occ]; x->claim_id = path->entity;
                    }
                }
                continue;
            }
            Cell *x = cell(fd, &path->entity);
            x->layer = 0; x->lateral_hop = 0; x->onward=ROUTE_OPEN; x->segment = 1; x->tier = path->tier;
            size_t plen = prn.n;
            /* Locate closest occurrence pair (p0, p1) of the two coupled prompt anchors
             * along this trajectory (preferring prompt order on equal separation) so
             * inter-anchor gap and order modulate both segment force and trajectory votes. */
            int p0 = -1, p1 = -1, best_span = INT_MAX, best_ordered = 0;
            int want_lt = (piv_occ < p_occ);
            int last_a = -1, last_b = -1;
            for (size_t k = 0; k < plen; k++) {
                int hit_a = lp_id_eq(&prn.v[k], &st->occ[piv_occ]) ||
                            (st->has_occ_lower[piv_occ] && lp_id_eq(&prn.v[k], &st->occ_lower[piv_occ]));
                int hit_b = lp_id_eq(&prn.v[k], &st->occ[p_occ]) ||
                            (st->has_occ_lower[p_occ] && lp_id_eq(&prn.v[k], &st->occ_lower[p_occ]));
                if (hit_a) {
                    last_a = (int)k;
                    if (last_b >= 0) {
                        int d = last_a - last_b;
                        int ord = !want_lt;
                        if (d < best_span || (d == best_span && ord && !best_ordered)) {
                            best_span = d; best_ordered = ord; p0 = last_a; p1 = last_b;
                        }
                    }
                }
                if (hit_b) {
                    last_b = (int)k;
                    if (last_a >= 0) {
                        int d = last_b - last_a;
                        int ord = want_lt;
                        if (d < best_span || (d == best_span && ord && !best_ordered)) {
                            best_span = d; best_ordered = ord; p0 = last_a; p1 = last_b;
                        }
                    }
                }
            }
            double geom_align = 1.0;
            if (p0 >= 0 && p1 >= 0) {
                int span_dist = abs(p1 - p0);
                int prompt_dist = abs(p_occ - piv_occ);
                if (prompt_dist < 1) prompt_dist = 1;
                int excess = span_dist > prompt_dist ? (span_dist - prompt_dist) : 0;
                double gap_factor = 1.0 / (1.0 + (double)excess * fw->lambda);
                double order_factor = best_ordered ? 1.0 : (1.0 - fw->lambda);
                geom_align = lp_cond_series(gap_factor, order_factor);
            }
            double dens = lp_clamp01(2.0 / (double)(plen >= 2 ? plen : 2));
            double pair_pull = lp_cond_parallel(st->role[piv_occ], st->role[p_occ]);
            x->force = lp_cond_parallel(x->force, lp_cond_series(lp_cond_series(dens, geom_align), pair_pull));
            x->routes[R_CONTAIN]++;
            bit_set(st->pool, &x->support, piv_occ); bit_set(st->pool, &x->support, p_occ);
            bit_set(st->pool, &x->direct_support, piv_occ); bit_set(st->pool, &x->direct_support, p_occ);
            if (plen >= 3 && lp_idmap_find(voted_paths,&path->entity)<0) {
                if (p0 >= 0 && p1 >= 0) {
                    /* The same path may be returned for multiple anchor pairs. */
                    lp_idmap_put(voted_paths, &path->entity, NULL);
                    Bits traj_sup; memset(&traj_sup, 0, sizeof traj_sup);
                    double traj_w = 0.0;
                    for (size_t k=0; k<plen; k++) matching_positions(st,&prn.v[k],&traj_sup);
                    for (int w=0; w<position_words(st); w++) {
                        for (uint64_t live=bit_word(&traj_sup, w); live; live&=live-1) {
                            int oi=64*w+__builtin_ctzll(live);
                            if (!lp_is_anchor_occ(st,oi,mean_anc_r)) {
                                bit_write(st->pool, &traj_sup, w, bit_word(&traj_sup, w) & (~(UINT64_C(1)<<(oi&63))));
                                continue;
                            }
                            traj_w+=st->role[oi];
                        }
                    }
                    bit_union(st->pool, &x->support, &traj_sup);
                    bit_union(st->pool, &x->direct_support, &traj_sup);
                    for (size_t k = 0; k < plen; k++) {
                        int skip_occ = lp_id_eq(&prn.v[k], &st->prompt) || lp_id_eq(&prn.v[k], &st->handle);
                        skip_occ |= lp_idmap_find(st->occurrence_keys,&prn.v[k])>=0;
                        if (skip_occ) continue;
                        bool unseen;
                        uint32_t *is_word=lp_idmap_get(word_atoms,prn.v+k,&unseen);
                        if (unseen) *is_word=lp_is_uax29_word_atom_id(prn.v+k);
                        if (!*is_word) continue;
                        int d0 = abs((int)k - p0), d1 = abs((int)k - p1);
                        int gap = d0 < d1 ? d0 : d1;
                        bool fresh = false;
                        TrajVote *tv = lp_idmap_at(vmap, lp_idmap_put(vmap, &prn.v[k], &fresh));
                        if (fresh) { memset(tv, 0, sizeof *tv); tv->last_r = SIZE_MAX; }
                        if (tv->last_r != vote_seq) {
                            tv->last_r = vote_seq;
                            tv->count++;
                            tv->attn += (dens * geom_align) / (1.0 + (double)gap);
                            if (traj_w > tv->best_sup_w) {
                                tv->best_sup_w = traj_w;
                                tv->sup = traj_sup;
                                tv->best_sup_hits = 1;
                                tv->paths[0] = path->entity;
                            } else if (traj_w == tv->best_sup_w && bit_equal(&tv->sup, &traj_sup)) {
                                if (tv->best_sup_hits == 1) tv->paths[1] = path->entity;
                                tv->best_sup_hits++;
                            }
                        }
                    }
                }
            }
        }
    }
    lp_joint_free(&joint);
    lp_idmap_free(word_atoms);
    lp_free(anchors);
    size_t nvm = lp_idmap_count(vmap);
    if (nvm > 0 && !envelope_hit(st)) {
        TrajectoryCandidate *topv=lp_alloc(nvm*sizeof *topv);
        int ntopv=0;
        for (size_t vi=0;vi<nvm;vi++) {
            const TrajVote *tv=lp_idmap_at(vmap,vi);
            if (tv->count<2 || tv->best_sup_hits<2) continue;
            topv[ntopv++]=(TrajectoryCandidate){*lp_idmap_key(vmap,vi),tv->count,tv->attn,0.0,tv->sup};
        }
        if (ntopv > 0) {
            lp_id *vids=lp_alloc((size_t)ntopv*sizeof *vids);
            lp_mask *vmask=lp_zalloc((size_t)ntopv*sizeof *vmask);
            for (int vi = 0; vi < ntopv; vi++) vids[vi] = topv[vi].id;
            const lp_highway *vhw = lp_highway_map(NULL);
            const lp_bank *role_bk = lp_program_candidate_roles(st, vhw, vids, ntopv, vmask);
            /* Every trajectory candidate already comes from >=2 visible physicality
             * rows (df >= 2) and cannot ground an answer without an attested claim.
             * Read only entity UPOS masks (B-tree PK lookup, ~0.5ms) here; candidate
             * posting counts (FW_E_SHARED) are measured lazily in SELECT only on
             * surviving attested candidates tied on higher election keys. */
            if (role_bk && !st->witness_scoped) {
                if (!require_probes(st,1)) {
                    lp_free(vids); lp_free(vmask); lp_free(topv);
                    lp_idmap_free(voted_paths); lp_idmap_free(vmap); lp_vec_free(&prn);
                    return;
                }
                double posting_start=now();
                lp_program_posting_stats(st,vids,ntopv,vmask,NULL,NULL);
                if (lp_program_cli_times && st->trace_out)
                    fprintf(st->trace_out,"[TIME] joint candidate masks=%0.1fms keys=%d\n",
                            (now()-posting_start)*1000.0,ntopv);
            }
            double mean_fw_role = lp_clamp01(1.0 - fw->lambda);
            if (fw->nrole > 0) {
                double rsum = 0.0;
                for (int z = 0; z < fw->nrole; z++) rsum += fw->role[z];
                mean_fw_role = rsum / (double)fw->nrole;
            }
            for (int vi = 0; vi < ntopv; vi++) {
                double role_w = mean_fw_role;
                if (role_bk && (vmask[vi] & lp_mask_field(role_bk))) {
                    double min_w = 2.0, max_w = -1.0; int hits = 0;
                    for (int z = 0; z < fw->nrole; z++) {
                        int64_t sl = lp_highway_slot(vhw, role_bk->list, &fw->id.role[z]);
                        if (sl >= 0 && lp_mask_has(vmask[vi], role_bk, (uint32_t)sl)) {
                            hits++;
                            if (fw->role[z] < min_w) min_w = fw->role[z];
                            if (fw->role[z] > max_w) max_w = fw->role[z];
                        }
                    }
                    if (hits == 1) role_w = max_w;
                    else if (hits > 1) role_w = (min_w < mean_fw_role || min_w <= fw->salience_floor) ? min_w : max_w;
                }
                if (role_w > 0.0) {
                    double attn_c = topv[vi].attn / (1.0 + topv[vi].attn);
                    topv[vi].score = lp_cond_series(attn_c, role_w);
                }
            }
            lp_free(vids);
            lp_free(vmask);
            lp_sort(topv,(size_t)ntopv,sizeof *topv,trajectory_order);
            for (int vi=0;vi<ntopv;vi++) {
                if (!(topv[vi].score > 0.0)) break;
                Cell *x = cell(fd, &topv[vi].id);
                if (topv[vi].count > x->traj_votes) {
                    const TrajVote *tv = lp_idmap_at(vmap, lp_idmap_find(vmap, &topv[vi].id));
                    memcpy(x->trajectory, tv->paths, sizeof x->trajectory);
                    x->trajectory_support = tv->sup;
                    x->traj_votes = topv[vi].count;
                }
                x->force = lp_cond_parallel(x->force, topv[vi].score);
                x->routes[R_CONTAIN]++;
                x->layer = 0;
                x->lateral_hop = 0;
                bit_union(st->pool, &x->support, &topv[vi].sup);
                bit_union(st->pool, &x->direct_support, &topv[vi].sup);
            }
        }
        lp_free(topv);
    }
    lp_idmap_free(voted_paths);
    lp_idmap_free(vmap);
    lp_vec_free(&prn);
}

/* Unified catalog/label coupling inside COUPLE:
 * Resolves open prompt anchors, multi-word spans, attested lateral base forms,
 * 0-ms in-RAM tier0.highway frame-element role names (ili -> fnframe -> fnfe),
 * and attested verbal activity relatives into language-tagged [lang, surface]
 * tuples (local BLAKE3), pre-filters via entity PK, and ingests resolved catalog
 * entities directly into the shared Field `fd` as first-class layer-0 cells.
 * Zero hardcoded entity/property IDs, relation names, or English words. */
enum { LABEL_DIRECT, LABEL_LEXICAL, LABEL_ROLE };
typedef struct { lp_id surf; Bits sup; double qual; uint8_t derivation; } LabelSurfCand;
typedef struct { lp_id id, claim; Bits sup; lp_rating r; double conf, score; uint8_t derivation, primary; size_t previous; } LabelEntCand;

static int cmp_label_ent(const void *a, const void *b){
    const LabelEntCand *x = a, *y = b;
    if (x->score != y->score) return x->score > y->score ? -1 : 1;
    if (x->conf != y->conf) return x->conf > y->conf ? -1 : 1;
    return memcmp(x->id.b, y->id.b, sizeof x->id.b);
}

static void push_label_surf(LabelSurfCand **arr, size_t *n, size_t *cap,
                            lp_idmap *seen, const lp_id *surf, Bits sup, double qual, uint8_t derivation){
    if (!surf || !bit_any(&sup)) return;
    bool fresh = false;
    size_t idx = lp_idmap_put(seen, surf, &fresh);
    if (!fresh) {
        size_t at = *(size_t *)lp_idmap_at(seen, idx);
        if (at < *n) {
            int nc = bit_count_and(&sup, &sup), oc = bit_count_and(&(*arr)[at].sup, &(*arr)[at].sup);
            if (nc > oc || (nc == oc && (derivation < (*arr)[at].derivation ||
                (derivation == (*arr)[at].derivation && qual > (*arr)[at].qual)))) {
                (*arr)[at].derivation=derivation;
                (*arr)[at].sup = sup;
                (*arr)[at].qual = qual;
            }
        }
        return;
    }
    lp_reserve((void **)arr, cap, *n + 1, sizeof **arr);
    *(size_t *)lp_idmap_at(seen, idx) = *n;
    (*arr)[(*n)++] = (LabelSurfCand){ .surf = *surf, .sup = sup, .qual = qual, .derivation = derivation };
}

static void push_label_ent(lp_idmap *heads, LabelEntCand **arr, size_t *n, size_t *cap,
                           const lp_id *id, Bits sup, lp_rating r, double conf, double score, lp_id claim, uint8_t derivation, bool primary){
    bool fresh;
    size_t *head = lp_idmap_get(heads, id, &fresh);
    if (fresh) *head = 0;
    for (size_t k = *head; k; k = (*arr)[k - 1].previous) {
        size_t i = k - 1;
        if (bit_equal(&(*arr)[i].sup, &sup)) {
            if (derivation > (*arr)[i].derivation) return;
            if (derivation < (*arr)[i].derivation || score > (*arr)[i].score || (score == (*arr)[i].score &&
                (conf > (*arr)[i].conf || (conf == (*arr)[i].conf &&
                 memcmp(claim.b, (*arr)[i].claim.b, sizeof claim.b) < 0)))) {
                (*arr)[i].derivation=derivation;
                (*arr)[i].primary=primary;
                (*arr)[i].r = r; (*arr)[i].conf = conf; (*arr)[i].score = score; (*arr)[i].claim = claim;
            }
            return;
        }
    }
    lp_reserve((void **)arr, cap, *n + 1, sizeof **arr);
    (*arr)[(*n)++] = (LabelEntCand){ .previous = *head, .id = *id, .claim = claim, .sup = sup, .r = r, .conf = conf, .score = score, .derivation = derivation, .primary = primary };
    *head = *n;
}

static lp_id lower_text_id(lp_text *c, const char *s, size_t n){
    if (!c || !s || !n || n >= 120) return (lp_id){{0}};
    uint8_t low[256]; size_t nl = 0;
    for (size_t p = 0; p < n; ) {
        uint32_t cp = 0;
        if (!lp_utf8_next((const uint8_t *)s, n, &p, &cp)) break;
        if (nl + 4 >= sizeof low) break;
        nl += lp_utf8_put((uint32_t)u_tolower((UChar32)cp), low + nl);
    }
    return nl ? lp_text_decompose(c, low, nl, NULL, NULL).id : (lp_id){{0}};
}

int lp_program_couple_labels(State *st, Field *fd, const lp_highway *hw){
    if (!st || !st->pg || !st->fw || !fd || envelope_hit(st)) return 0;
    const Firmware *fw = st->fw;
    if (fw->nlabel_predicate <= 0 || st->nlang <= 0) return 0;

    double mean_r = lp_mean_composed_role(st);
    Bits anc = {0};
    for (int i = 0; i < st->nocc; i++) {
        if (st->composed[i] && bit_test(&st->open, i) && st->polarity[i] >= 0 && lp_is_anchor_occ(st, i, mean_r))
            bit_set(st->pool, &anc, i);
    }
    int n_anc = bit_count_and(&anc, &anc);
    if (n_anc <= 0) return 0;

    /* Zero extra probes on single-anchor or coordinated prompts whose anchors
     * already resolved to WordNet/CILI lexical origins (e.g. "What is a dog?"). */
    int coordinated = (n_anc >= 2) && lp_program_anchors_coordinated(st, hw);
    if (n_anc == 1 || coordinated) {
        Bits lex_cov = {0};
        for (int z = 0; z < fd->n; z++) {
            const Cell *cx = &fd->c[z];
            if (cx->lexical_conf > 0.0 && bit_count_and(&cx->lexical_support, &anc) > 0)
                bit_union(st->pool, &lex_cov, &cx->lexical_support);
        }
        if (bit_count_and(&lex_cov, &anc) >= n_anc) return 0;
    }

    LabelSurfCand *surfs = NULL;
    size_t nsurf = 0, surf_cap = 0;
    lp_idmap *surf_seen = lp_idmap_sized(sizeof(size_t));

    for (int i = 0; i < st->nocc; i++) {
        if (!bit_test(&anc, i) || !st->composed[i] || st->polarity[i] < 0) continue;
        Bits b = {0}; bit_set(st->pool, &b, i);
        push_label_surf(&surfs, &nsurf, &surf_cap, surf_seen, &st->occ[i], b, 1.0, 0);
        if (st->has_occ_lower[i])
            push_label_surf(&surfs, &nsurf, &surf_cap, surf_seen, &st->occ_lower[i], b, 0.95, 0);
    }
    for (int s = 0; s < st->nspans; s++) {
        if (st->spans[s].length < 2) continue;
        Bits sp = st->spans[s].support;
        bit_intersect(st->pool, &sp, &anc);
        int cnt = bit_count_and(&sp, &sp);
        if (cnt >= 1)
            push_label_surf(&surfs, &nsurf, &surf_cap, surf_seen, &st->spans[s].id, sp, cnt >= 2 ? 1.15 : 0.90, 0);
    }

    /* Pull 1-hop attested base forms in fd (e.g. wrote -> write) plus 0-ms
     * in-RAM tier0.highway crosswalks from verbal CILI concepts -> FrameNet
     * frames -> FrameNet frame-element role names (e.g. Text_creation -> Author). */
    const lp_bank *upos_bank = hw ? lp_highway_bank(hw, "upos") : NULL;
    const lp_tier0_record *verb_rec = (upos_bank && upos_bank->list)
        ? lp_highway_at(hw, upos_bank->list, LP_UPOS_SLOT_VERB) : NULL;
    const lp_tier0_record *propn_rec = (upos_bank && upos_bank->list)
        ? lp_highway_at(hw, upos_bank->list, LP_UPOS_SLOT_PROPN) : NULL;
    const lp_list *fnfe_list = hw ? lp_highway_list(hw, "fnfe") : NULL;
    typedef struct { lp_id id, rel; Bits sup; double conf; uint8_t derivation; } LabelBase;
    typedef struct { int cell_idx; lp_id id; Bits sup; double qual; } PropnLatCand;
    LabelBase *bases = NULL; size_t nbase = 0, base_cap = 0;
    PropnLatCand *propn_lat = NULL; size_t npropn_lat = 0, propn_lat_cap = 0;
    lp_idmap *base_seen = lp_idmap_new();

    for (int z = 0; z < fd->n; z++) {
        const Cell *x = &fd->c[z];
        if (x->hub) continue;
        /* In-RAM tier0.highway: verbal CILI concept -> fnframe -> fnfe role names (0 DB trips). */
        if (hw && fnfe_list && x->lexical_conf > 0.0 && bit_count_and(&x->lexical_support, &anc) == 1) {
            Bits xs = x->lexical_support;
            bit_intersect(st->pool, &xs, &anc);
            int is_verb_anc = 0;
            for (int i = 0; i < st->nocc && !is_verb_anc; i++)
                if (bit_test(&xs, i) && verb_rec && lp_id_eq(&st->role_read[i], &verb_rec->id)) is_verb_anc = 1;
            int list; uint32_t slot;
            if (is_verb_anc && lp_reading_of(hw, &x->id, &list, &slot)) {
                const lp_list *fnframe_list = lp_highway_list(hw, "fnframe");
                const lp_edge *fe = NULL;
                size_t nfe = lp_highway_edges(hw, hw->list[list].name, slot, "fnframe", &fe);
                for (size_t k = 0; k < nfe; k++) {
                    if (fnframe_list) {
                        const char *const *fparts = NULL;
                        size_t nfp = lp_highway_identifier_parts(hw, fnframe_list, fe[k].to, &fparts);
                        if (nfp >= 1 && fparts[nfp - 1] && *fparts[nfp - 1]) {
                            lp_id fid = lower_text_id(st->c, fparts[nfp - 1], strlen(fparts[nfp - 1]));
                            if (!lp_id_eq(&fid, &(lp_id){{0}}))
                                push_label_surf(&surfs, &nsurf, &surf_cap, surf_seen, &fid, xs, 0.76 * x->lexical_conf, LABEL_LEXICAL);
                        }
                    }
                    const lp_edge *roles = NULL;
                    size_t nr = lp_highway_edges(hw, "fnframe", fe[k].to, "fnfe", &roles);
                    for (size_t r = 0; r < nr; r++) {
                        const char *const *parts = NULL;
                        size_t np = lp_highway_identifier_parts(hw, fnfe_list, roles[r].to, &parts);
                        if (np >= 2 && parts[np - 1] && *parts[np - 1]) {
                            lp_id rid = lower_text_id(st->c, parts[np - 1], strlen(parts[np - 1]));
                            if (!lp_id_eq(&rid, &(lp_id){{0}}))
                                push_label_surf(&surfs, &nsurf, &surf_cap, surf_seen, &rid, xs, 0.72 * x->lexical_conf, LABEL_ROLE);
                        }
                    }
                }
                /* Also seed verb CILI concept into bases so attested inflected
                 * members ([died, member, i23529]) surface in the same batch. */
                bool fresh = false;
                lp_idmap_put(base_seen, &x->id, &fresh);
                if (fresh) {
                    lp_reserve((void **)&bases, &base_cap, nbase + 1, sizeof *bases);
                    bases[nbase++] = (LabelBase){ .id = x->id, .rel = {{0}}, .sup = xs, .conf = x->lexical_conf, .derivation = LABEL_LEXICAL };
                }
            }
        }
        if (!x->has_r || x->segment || !lp_is_uax29_word_atom_id(&x->id)) continue;
        if (hw && lp_highway_contains(hw, &x->id)) continue;
        Bits xs = x->support;
        bit_intersect(st->pool, &xs, &anc);
        if (bit_count_and(&xs, &xs) != 1) continue;
        double c = lp_confidence(&x->r, fw->k);
        if (!(c > 0.0) || !is_lateral_hop_rel(st, &x->rel)) continue;
        int is_propn_anc = 0;
        for (int i = 0; i < st->nocc && !is_propn_anc; i++)
            if (bit_test(&xs, i) && propn_rec && lp_id_eq(&st->role_read[i], &propn_rec->id)) is_propn_anc = 1;
        if (is_propn_anc) {
            if (x->has_mask) {
                if (!((x->mask >> (8u + LP_UPOS_SLOT_PROPN)) & 1ull)) continue;
                push_label_surf(&surfs, &nsurf, &surf_cap, surf_seen, &x->id, xs, 0.80 * c, LABEL_LEXICAL);
            } else {
                lp_reserve((void **)&propn_lat, &propn_lat_cap, npropn_lat + 1, sizeof *propn_lat);
                propn_lat[npropn_lat++] = (PropnLatCand){ .cell_idx = z, .id = x->id, .sup = xs, .qual = 0.80 * c };
            }
            continue;
        }
        push_label_surf(&surfs, &nsurf, &surf_cap, surf_seen, &x->id, xs, 0.80 * c, LABEL_LEXICAL);
        int is_verb_anc = 0;
        for (int i = 0; i < st->nocc && !is_verb_anc; i++)
            if (bit_test(&xs, i) && verb_rec && lp_id_eq(&st->role_read[i], &verb_rec->id)) is_verb_anc = 1;
        if (x->layer == 0 && is_verb_anc) {
            bool fresh = false;
            lp_idmap_put(base_seen, &x->id, &fresh);
            if (fresh) {
                lp_reserve((void **)&bases, &base_cap, nbase + 1, sizeof *bases);
                bases[nbase++] = (LabelBase){ .id = x->id, .rel = x->rel, .sup = xs, .conf = c, .derivation = LABEL_ROLE };
            }
        }
    }
    /* Also seed bases with the prompt's own bare verb anchor(s) so base-form
     * periphrastic questions ("Where did X die?", "Who did X marry?") expand
     * inbound attested lemma inflections ([died, lemma, die] -> died) in the
     * same single filtered-endpoint batch. */
    if (verb_rec && n_anc >= 2) {
        for (int i = 0; i < st->nocc; i++) {
            if (!bit_test(&anc, i) || !st->composed[i] || st->polarity[i] < 0) continue;
            if (!lp_id_eq(&st->role_read[i], &verb_rec->id)) continue;
            bool fresh = false;
            lp_idmap_put(base_seen, &st->occ[i], &fresh);
            if (fresh) {
                Bits vs = {0}; bit_set(st->pool, &vs, i);
                lp_reserve((void **)&bases, &base_cap, nbase + 1, sizeof *bases);
                bases[nbase++] = (LabelBase){ .id = st->occ[i], .rel = {{0}}, .sup = vs, .conf = 1.0, .derivation = LABEL_LEXICAL };
            }
        }
    }
    lp_idmap_free(base_seen);

    if (npropn_lat > 0 && !st->witness_scoped && require_probes(st, 1)) {
        lp_id *pids = lp_alloc(npropn_lat * sizeof *pids);
        lp_mask *pmasks = lp_zalloc(npropn_lat * sizeof *pmasks);
        for (size_t i = 0; i < npropn_lat; i++) pids[i] = propn_lat[i].id;
        lp_program_posting_stats(st, pids, (int)npropn_lat, pmasks, NULL, NULL);
        for (size_t i = 0; i < npropn_lat; i++) {
            fd->c[propn_lat[i].cell_idx].mask = pmasks[i];
            fd->c[propn_lat[i].cell_idx].has_mask = 1;
            if ((pmasks[i] >> (8u + LP_UPOS_SLOT_PROPN)) & 1ull)
                push_label_surf(&surfs, &nsurf, &surf_cap, surf_seen, &propn_lat[i].id, propn_lat[i].sup, propn_lat[i].qual, LABEL_LEXICAL);
        }
        lp_free(pmasks); lp_free(pids);
    }
    lp_free(propn_lat);

    if (nbase > 0 && n_anc >= 2 && require_probes(st, 1)) {
        lp_id *bkeys = lp_alloc(nbase * sizeof *bkeys);
        lp_idmap *rels = lp_idmap_new();
        for (size_t i = 0; i < nbase; i++) {
            bkeys[i] = bases[i].id;
            if (!lp_id_eq(&bases[i].rel, &(lp_id){{0}})) lp_idmap_put(rels, &bases[i].rel, NULL);
        }
        for (int a = 0; a < fw->nactivity; a++) lp_idmap_put(rels, &fw->id.activity[a], NULL);
        EndpointRows rel_rows = read_filtered_endpoints(st, bkeys, (int)nbase,
            lp_idmap_keys(rels), (int)lp_idmap_count(rels));
        lp_idmap_free(rels); lp_free(bkeys);
        Ids pts = {0};
        for (int r = 0; r < rel_rows.n; r++) {
            int s = rel_rows.rows[r].src;
            if (s < 0 || (size_t)s >= nbase || !rel_rows.rows[r].claim || !rel_rows.rows[r].stood) continue;
            path_into(&pts, endpoint_path(&rel_rows.rows[r]));
            if (pts.n != 3 || lp_tuple_other(pts.v, pts.n, &bases[s].id) != 0) continue;
            if (!lp_is_uax29_word_atom_id(&pts.v[0]) || (hw && lp_highway_contains(hw, &pts.v[0]))) continue;
            double ec = lp_confidence(&rel_rows.rows[r].r, fw->k);
            if (ec > 0.0)
                push_label_surf(&surfs, &nsurf, &surf_cap, surf_seen, &pts.v[0], bases[s].sup,
                                0.70 * lp_cond_series(bases[s].conf, ec), bases[s].derivation);
        }
        lp_vec_free(&pts);
        release_endpoint_rows(&rel_rows);
    }
    lp_free(bases);
    lp_idmap_free(surf_seen);

    if (nsurf == 0 || envelope_hit(st)) { lp_free(surfs); return 0; }
    if (nsurf > (size_t)INT_MAX / (size_t)st->nlang) {
        lp_free(surfs);
        st->path_error = 1;
        return 0;
    }

    int nlang_use = st->nlang;
    if (nsurf > (size_t)INT_MAX / (2u * (size_t)nlang_use)) {
        lp_free(surfs);
        st->path_error = 1;
        return 0;
    }
    /* Recipes attest language-tagged catalog labels in both tuple orders:
     * [lang, surface] (wikidata-catalog/world-core) and [surface, lang]
     * (wikidata/entities.recipe). Probe both and let posting presence drop
     * nonexistent pairs in one B-tree check before endpoint scans. */
    size_t nlbl_cap = 2u * nsurf * (size_t)nlang_use;
    lp_id *lbl_ids = lp_alloc(nlbl_cap * sizeof *lbl_ids);
    size_t *lbl_surf = lp_alloc(nlbl_cap * sizeof *lbl_surf);
    size_t nlbl = 0;
    for (size_t si = 0; si < nsurf; si++) {
        for (int y = 0; y < nlang_use; y++) {
            lp_id pair_ls[2] = { st->lang[y], surfs[si].surf };
            lp_id_compose(pair_ls, 2, &lbl_ids[nlbl]);
            lbl_surf[nlbl++] = si;
            if (!lp_id_eq(&st->lang[y], &surfs[si].surf)) {
                lp_id pair_sl[2] = { surfs[si].surf, st->lang[y] };
                lp_id_compose(pair_sl, 2, &lbl_ids[nlbl]);
                lbl_surf[nlbl++] = si;
            }
        }
    }

    size_t nlive = nlbl;
    if (!st->witness_scoped && nlbl > 0u && require_probes(st, 1)) {
        uint8_t *lbl_has = lp_zalloc(nlbl);
        lp_program_posting_stats(st, lbl_ids, (int)nlbl, NULL, lbl_has, NULL);
        nlive = 0;
        for (size_t k = 0; k < nlbl; k++) {
            if (lbl_has[k]) {
                lbl_ids[nlive] = lbl_ids[k];
                lbl_surf[nlive] = lbl_surf[k];
                nlive++;
            }
        }
        lp_free(lbl_has);
    }

    LabelEntCand *ents = NULL; size_t nent = 0, ent_cap = 0;
    lp_idmap *heads = lp_idmap_sized(sizeof(size_t));
    if (nlive > 0 && require_probes(st, 1)) {
        EndpointRows lrows = read_filtered_endpoints(st, lbl_ids, (int)nlive,
            fw->id.label_rel, fw->nlabel_predicate);
        Ids pts = {0};
        for (int r = 0; r < lrows.n; r++) {
            int src = lrows.rows[r].src;
            if (src < 0 || (size_t)src >= nlive || !lrows.rows[r].claim || !lrows.rows[r].stood) continue;
            path_into(&pts, endpoint_path(&lrows.rows[r]));
            if (pts.n != 3 || !lp_id_eq(&pts.v[2], &lbl_ids[src])) continue;
            if (lp_id_eq(&pts.v[0], &st->prompt) || lp_id_eq(&pts.v[0], &st->handle)) continue;
            double ec = lp_confidence(&lrows.rows[r].r, fw->k);
            if (!(ec > 0.0)) continue;
            int is_primary = lp_id_eq(&pts.v[1], &fw->id.label_rel[0]);
            size_t si = lbl_surf[src];
            /* Indirect verbal role names (fnfe / activity projections, e.g. Purpose)
             * require an exact primary label match (e.g. Author -> P50 "author"),
             * never noisy aliases ("purpose"/"role"/"for" -> P366 "has use"). */
            if (surfs[si].derivation==LABEL_ROLE && !is_primary) continue;
            double sc = ec * (is_primary ? 1.0 : 0.90) * surfs[si].qual;
            push_label_ent(heads, &ents, &nent, &ent_cap, &pts.v[0], surfs[si].sup, lrows.rows[r].r, ec, sc, lrows.rows[r].entity, surfs[si].derivation, is_primary);
        }
        lp_vec_free(&pts);
        release_endpoint_rows(&lrows);
    }
    lp_idmap_free(heads);
    lp_free(lbl_ids); lp_free(lbl_surf); lp_free(surfs);

    if (nent == 0 || envelope_hit(st)) { lp_free(ents); return 0; }
    lp_sort(ents, nent, sizeof *ents, cmp_label_ent);

    /* Each (identity, occurrence support) has one entry. Do not let a
     * permutation of the labels change which joins LAYER can prove. */

    /* Batch-fetch entity.mask only (~0.5 ms B-tree PK lookup); posting df is
     * measured lazily in LAYER only on cells that actually enter a LAYER round,
     * avoiding expensive 9-partition GIN scans during ATTEND on resolved turns. */
    lp_idmap *emap = lp_idmap_new();
    for (size_t i = 0; i < nent; i++) lp_idmap_put(emap, &ents[i].id, NULL);
    size_t nu = lp_idmap_count(emap);
    if (nu > INT_MAX) {
        lp_idmap_free(emap); lp_free(ents);
        st->path_error = 1;
        return 0;
    }
    lp_mask *emasks = lp_zalloc(nu * sizeof *emasks);
    LpPostingStats *stats = lp_zalloc(nu * sizeof *stats);
    int have_stats = 0;
    if (!st->witness_scoped && nu > 0 && require_probes(st, 1)) {
        lp_program_posting_stats(st, lp_idmap_keys(emap), (int)nu, emasks, NULL, stats);
        have_stats = 1;
    }

    int added = 0;
    for (size_t i = 0; i < nent; i++) {
        Cell *x = cell(fd, &ents[i].id);
        int64_t ui = lp_idmap_find(emap, &ents[i].id);
        if (have_stats && ui >= 0) {
            x->mask = emasks[ui]; x->has_mask = 1;
            x->label_df = stats[ui].df;
        }
        int new_cov = bit_count_and(&ents[i].sup, &anc);
        uint8_t prior=x->label_indirect ? LABEL_ROLE : x->label_projected ? LABEL_LEXICAL : LABEL_DIRECT;
        int old_cov = x->label_origin ? bit_count_and(&x->label_support, &anc) : 0;
        /* One label proof covers only its own positions. Route support
         * below still contains the union of all competing nominations. */
        if (!x->label_origin || new_cov > old_cov ||
            (new_cov == old_cov && (ents[i].derivation < prior ||
             (ents[i].derivation == prior && (ents[i].conf > x->label_conf ||
              (ents[i].conf == x->label_conf && memcmp(ents[i].claim.b,x->label_claim.b,sizeof x->label_claim.b)<0)))))) {
            x->label_origin = 1;
            x->label_indirect = ents[i].derivation==LABEL_ROLE;
            x->label_projected = ents[i].derivation!=LABEL_DIRECT;
            x->label_primary = ents[i].primary;
            x->label_support = ents[i].sup;
            x->label_conf = ents[i].conf;
            x->label_claim = ents[i].claim;
        }
        x->bridge = 1;
        x->layer = 0;
        x->lateral_hop = 0;
        x->onward = ROUTE_OPEN;
        x->routes[R_CLAIM]++;
        x->force = lp_cond_parallel(x->force, ents[i].score);
        bit_union(st->pool, &x->support, &ents[i].sup);
        bit_union(st->pool, &x->direct_support, &ents[i].sup);
        if (!x->has_r || ents[i].conf > lp_confidence(&x->r, fw->k)) {
            x->r = ents[i].r; x->has_r = 1; x->rel = fw->id.label_rel[0]; x->claim_id = ents[i].claim;
        }
        if (ents[i].conf > x->chain_conf) x->chain_conf = ents[i].conf;
        added++;
    }
    if (lp_program_cli_times && st->trace_out)
        fprintf(st->trace_out, "[TIME] couple_labels anc=%d bindings=%zu unique=%zu\n", n_anc, nent, nu);

    lp_free(stats); lp_free(emasks);
    lp_idmap_free(emap);
    lp_free(ents);
    return added;
}

/* Universal language- and POS-qualified concept coupling inside ATTEND:
 * Composes local BLAKE3 handles [surface, lang] and [surface, lang, resolved_upos]
 * for open prompt anchors, verified spans, and attested base lemmas; batch-checks
 * PK presence + df once (~1 ms), fetches standing claims for live concepts, runs
 * the Plane 3/4 predicate bridge across their relation heads, unwraps in-language
 * target tuples [surface, lang[, upos]] onto clean realizable cells, and preserves
 * directional order (anchor before predicate favors [anchor, rel, ?]).
 * Zero hardcoded corpus names, relation names, or English words. */
/* Universal language/POS-qualified concept coupling ([surface, lang] and
 * [surface, lang, upos]) using REAL POSITIVE GIN INTERSECTION
 * (WHERE path @> ARRAY[concept, matched_rel]) instead of unfiltered scans or
 * arbitrary count caps:
 *   1. Resolve exact substrate relation IDs matching the prompt's predicate spans
 *      (via Plane 3 4D S^3 Frechet + Plane 4 UCD + attested CILI synset siblings)
 *      in 1 ms BEFORE touching concept postings.
 *   2. If no predicate relation matches, return immediately (0 unfiltered rows
 *      scanned on unrelated prompts like multi-sentence math/QA).
 *   3. Otherwise batch-check concept PK presence and run read_filtered_endpoints
 *      (positive GIN intersection [concept, rel]) over ALL live concepts, unwrap
 *      in-language [surface, lang[, upos]] targets, and preserve directional order. */
int lp_program_couple_concepts(State *st, Field *fd, const lp_highway *hw){
    if (!st || !st->pg || !st->rd || !st->fw || !fd || !hw || st->witness_scoped ||
        st->nlang <= 0 || envelope_hit(st))
        return 0;
    const Firmware *fw = st->fw;
    const lp_list *lang_list = lp_highway_list(hw, "language");
    const lp_bank *upos_bk = lp_highway_bank(hw, "upos");
    if (!lang_list) return 0;

    lp_idmap *matched_rels = lp_idmap_new();
    int nrels = lp_program_resolve_predicate_rels(st, fd, matched_rels);
    if (nrels <= 0 || envelope_hit(st)) {
        lp_idmap_free(matched_rels);
        return 0;
    }

    typedef struct { lp_id id; Bits sup; int first_occ; double pull; } ConceptKey;
    ConceptKey *ck = NULL;
    size_t nck = 0, ccap = 0;
    lp_idmap *seen = lp_idmap_new();

    double mean_r = lp_mean_composed_role(st);
    int nlang_use = st->nlang;
    for (int i = 0; i < st->nocc; i++) {
        if (!st->composed[i] || !bit_test(&st->open, i) || st->polarity[i] < 0) continue;
        if (!lp_is_anchor_occ(st, i, mean_r)) continue;
        Bits sup = {0}; bit_set(st->pool, &sup, i);
        lp_id surfs[2]; int ns = 0;
        surfs[ns++] = st->occ[i];
        if (st->has_occ_lower[i]) surfs[ns++] = st->occ_lower[i];
        int has_upos = !lp_id_eq(&st->role_read[i], &(lp_id){{0}});
        for (int s = 0; s < ns; s++) {
            for (int y = 0; y < nlang_use; y++) {
                lp_id p2[2] = { surfs[s], st->lang[y] }, c2;
                lp_id_compose(p2, 2, &c2);
                bool fresh = false;
                lp_idmap_put(seen, &c2, &fresh);
                if (fresh) {
                    lp_reserve((void **)&ck, &ccap, nck + 1, sizeof *ck);
                    ck[nck++] = (ConceptKey){ c2, sup, i, st->role[i] };
                }
                if (has_upos) {
                    lp_id p3[3] = { surfs[s], st->lang[y], st->role_read[i] }, c3;
                    lp_id_compose(p3, 3, &c3);
                    lp_idmap_put(seen, &c3, &fresh);
                    if (fresh) {
                        lp_reserve((void **)&ck, &ccap, nck + 1, sizeof *ck);
                        ck[nck++] = (ConceptKey){ c3, sup, i, st->role[i] };
                    }
                }
            }
        }
    }
    /* Also include verified multi-word prompt spans covering >= 1 open anchor. */
    for (int sp = 0; sp < st->nspans; sp++) {
        if (st->spans[sp].length < 2 || st->spans[sp].length > 9) continue;
        Bits sup = st->spans[sp].support;
        bit_intersect(st->pool, &sup, &st->open);
        if (!bit_any(&sup)) continue;
        int first_o = -1; double pull = 0.0;
        for (int i = 0; i < st->nocc; i++) {
            if (!bit_test(&sup, i)) continue;
            if (first_o < 0) first_o = i;
            if (st->role[i] > pull) pull = st->role[i];
        }
        if (pull < fw->salience_floor) continue;
        for (int y = 0; y < nlang_use; y++) {
            lp_id p2[2] = { st->spans[sp].id, st->lang[y] }, c2;
            lp_id_compose(p2, 2, &c2);
            bool fresh = false;
            lp_idmap_put(seen, &c2, &fresh);
            if (fresh) {
                lp_reserve((void **)&ck, &ccap, nck + 1, sizeof *ck);
                ck[nck++] = (ConceptKey){ c2, sup, first_o, pull };
            }
        }
    }
    lp_idmap_free(seen);
    if (nck > INT_MAX) st->path_error = 1;
    if (!nck || nck > INT_MAX || !require_probes(st, 1)) { lp_idmap_free(matched_rels); lp_free(ck); return 0; }

    lp_id *cids = lp_alloc(nck * sizeof *cids);
    for (size_t k = 0; k < nck; k++) cids[k] = ck[k].id;
    uint8_t *chas = lp_zalloc(nck);
    lp_program_posting_stats(st, cids, (int)nck, NULL, chas, NULL);

    ConceptKey *live = lp_alloc(nck * sizeof *live);
    lp_id *live_ids = lp_alloc(nck * sizeof *live_ids);
    int nlive = 0;
    for (size_t k = 0; k < nck; k++) {
        if (!chas[k]) continue;
        live[nlive] = ck[k];
        live_ids[nlive] = ck[k].id;
        nlive++;
    }
    lp_free(chas); lp_free(cids); lp_free(ck);
    if (!nlive || !require_probes(st, 1)) {
        lp_idmap_free(matched_rels);
        lp_free(live); lp_free(live_ids);
        return 0;
    }

    /* Positive GIN intersection: fetch ONLY claims matching [concept, matched_rel] */
    EndpointRows er = read_filtered_endpoints(st, live_ids, nlive,
        lp_idmap_keys(matched_rels), (int)lp_idmap_count(matched_rels));
    lp_idmap_free(matched_rels);
    if (!er.n) {
        release_endpoint_rows(&er);
        lp_free(live); lp_free(live_ids);
        return 0;
    }

    lp_idmap *tgt_set = lp_idmap_new();
    for (int i = 0; i < er.n; i++) {
        if (!er.rows[i].claim || !er.rows[i].stood || !er.rows[i].path || er.rows[i].path_len <= 0) continue;
        int s = er.rows[i].src;
        if (s < 0 || s >= nlive) continue;
        lp_path pp = lp_path_of(er.rows[i].path, (size_t)er.rows[i].path_len);
        if (pp.n != 3) continue;
        lp_id p0 = lp_path_id(pp, 0), p2 = lp_path_id(pp, 2);
        lp_id other_id = lp_id_eq(&p0, &live_ids[s]) ? p2 : (lp_id_eq(&p2, &live_ids[s]) ? p0 : (lp_id){{0}});
        if (!lp_id_eq(&other_id, &(lp_id){{0}})) lp_idmap_put(tgt_set, &other_id, NULL);
    }
    if (lp_idmap_count(tgt_set) > 0 && !envelope_hit(st)) {
        uint64_t r0 = reader_trips(st->rd);
        reader_prefetch_direct(st->rd, lp_idmap_keys(tgt_set), lp_idmap_count(tgt_set));
        uint64_t rt = reader_trips(st->rd) - r0;
        st->trips += rt; st->work.db_probes += rt;
    }
    lp_idmap_free(tgt_set);

    int added = 0;
    for (int i = 0; i < er.n; i++) {
        const Hold *row = &er.rows[i];
        if (!row->claim || !row->stood || !row->path || row->path_len <= 0) continue;
        if (!hold_passes_fw_filters(fw, row)) continue;
        if (lp_is_internal_metadata_path(st->c, row->path, (size_t)row->path_len)) continue;
        int s = row->src;
        if (s < 0 || s >= nlive) continue;
        lp_path pp = lp_path_of(row->path, (size_t)row->path_len);
        if (pp.n != 3) continue;
        lp_id v[3] = { lp_path_id(pp, 0), lp_path_id(pp, 1), lp_path_id(pp, 2) };
        if (!head_read(fw, v, 3) || internal_head(st, &v[1])) continue;
        int other = lp_id_eq(&v[0], &live_ids[s]) ? 2 : (lp_id_eq(&v[2], &live_ids[s]) ? 0 : -1);
        if (other < 0 || lp_id_eq(&v[other], &st->prompt) || lp_id_eq(&v[other], &st->handle)) continue;
        if (lp_highway_bank_of(hw, &v[other], NULL)) continue;
        if (row->matches <= 0 || !(row->r.rating > LP_GLICKO_RATING)) continue;

        double raw_c = lp_confidence(&row->r, fw->k);
        double sw = strand_weight(fw, fw->id.weigh, v, 3);
        double conf = lp_cond_series(raw_c, sw);
        if (!(conf > 0.0)) continue;

        Bits pred_sup = {0}, pred_nsup = {0};
        double eff_pull = live[s].pull;
        int has_pred_occ = lp_match_prompt_predicate_occ(st, v, 3, &pred_sup, &pred_nsup, &eff_pull);
        if (!has_pred_occ) continue;
        /* When the prompt explicitly asks for the relation (e.g. "opposite" -> Antonym/antonym),
         * satisfy that obligation positively rather than negating the candidate. */
        int flip_occ = bit_any(&pred_nsup) ? 1 : 0;

        /* Unwrap language/POS-qualified target tuples [surface, lang[, upos]]
         * and filter out foreign-language targets cleanly. */
        lp_id target_id = v[other];
        int target_inlang = 0;
        lp_id tparts[4];
        size_t tnp = reader_parts(st->rd, &target_id, NULL, 0);
        if ((tnp == 2 || tnp == 3) && reader_parts(st->rd, &target_id, tparts, tnp) == tnp) {
            int all_cp = 1;
            for (size_t k = 0; k < tnp && all_cp; k++)
                if (lp_tier0_codepoint(T0, &tparts[k]) < 0) all_cp = 0;
            if (!all_cp && lp_highway_slot(hw, lang_list, &tparts[1]) >= 0) {
                int pos_ok = (tnp == 2) || (upos_bk && lp_highway_slot(hw, upos_bk->list, &tparts[2]) >= 0);
                if (pos_ok) {
                    int lang_match = 0;
                    for (int y = 0; y < st->nlang && !lang_match; y++)
                        lang_match = lp_id_eq(&tparts[1], &st->lang[y]);
                    if (!lang_match) continue;
                    target_id = tparts[0];
                    target_inlang = 1;
                }
            }
        }
        if (lp_prompt_first(st, &target_id) >= 0) continue;

        /* Directional coherence (Plane 2): when the anchor precedes the predicate
         * ("wheel part of", "knife used for", "cheetah capable of"), forward triples
         * [anchor, rel, X] keep full confidence while reverse triples [X, rel, anchor] attenuate. */
        if (other == 0) {
            int pred_after = 0;
            for (int j = live[s].first_occ + 1; j < st->nocc && !pred_after; j++)
                if (bit_test(&pred_sup, j)) pred_after = 1;
            if (pred_after) conf = lp_cond_series(conf, fw->lambda);
        }

        double step_g = lp_cond_series(conf, eff_pull);
        int before = fd->n;
        Cell *x = cell(fd, &target_id);
        int is_new = (fd->n > before);
        x->routes[R_CLAIM]++;
        x->force = lp_cond_parallel(x->force, step_g);
        if (target_inlang) x->inlang = 1;
        if (is_new) { x->layer = 0; x->lateral_hop = 0; }
        else x->lateral_hop = 0;
        lp_note_onward(x, 0, 0);

        Bits comb = live[s].sup;
        if (!flip_occ) bit_union(st->pool, &comb, &pred_sup);
        if (flip_occ) {
            bit_union(st->pool, &x->neg_support, &comb);
        } else {
            bit_union(st->pool, &x->support, &comb);
            bit_union(st->pool, &x->direct_support, &comb);
            retain_tuple_support(st, x, row->entity, 1, conf, comb);
            head_note(st, x, &v[1], step_g, &comb);
        }
        if (!x->has_r || conf > lp_confidence(&x->r, fw->k)) {
            x->r = row->r; x->has_r = 1; x->via = live_ids[s]; x->rel = v[1]; x->claim_id = row->entity;
        }
        if (raw_c > x->chain_conf) x->chain_conf = raw_c;
        added++;
    }
    if (lp_program_cli_times && st->trace_out)
        fprintf(st->trace_out, "[TIME] couple_concepts live=%d rels=%d rows=%d added=%d\n", nlive, nrels, er.n, added);

    release_endpoint_rows(&er);
    lp_free(live);
    lp_free(live_ids);
    return added;
}
