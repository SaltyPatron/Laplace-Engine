/* Forward stage COUPLE: indexed container/claim coupling, 4D trajectory shape metrics, continuations, and context. */
#include "program_internal.h"
#include <unicode/uchar.h>

void lp_index_internal_heads(State *st, const Hold *holds, int count){
    if (!st->fw->ninternal_bank || count <= 0) return;
    const lp_highway *hw = lp_highway_map(NULL);
    if (!st->internal_heads) st->internal_heads = lp_idmap_new();
    lp_idmap *pending = lp_idmap_new();
    for (int i = 0; i < count; i++) {
        const Hold *h = &holds[i];
        if (!h->claim || !h->stood || !h->path || h->path_len <= 0) continue;
        lp_path path = lp_path_of(h->path, (size_t)h->path_len);
        if (path.n < 3) continue;
        lp_id id = lp_path_id(path, 1);
        if (internal_head(st, &id)) continue;
        if (firmware_internal_bank(st->fw, hw, &id)) lp_idmap_put(st->internal_heads, &id, NULL);
        else if (st->rd && lp_tier0_codepoint(T0, &id) < 0) lp_idmap_put(pending, &id, NULL);
    }
    /* The producer can retain [base, subtype] or [base, ':', subtype].
     * Inspect the ordered children, without splitting or normalizing text. */
    size_t n = lp_idmap_count(pending);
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
    qsort(o, (size_t)n, sizeof(int), row_cmp);
    return o;
}

static int curve_order(const void *a, const void *b){
    const Curve *x = a, *y = b;
    return x->d < y->d ? -1 : x->d > y->d ? 1 : memcmp(&x->id, &y->id, 16);
}
static double shape_measure(int shape, double shape_n, const double *a, size_t na, const double *b, size_t nb){
    switch (shape) {
    case FW_OUTLIERS: return lp_frechet4_outliers(a, na, b, nb, (unsigned)shape_n);
    case FW_DTW: { size_t s; double d = lp_dtw4(a, na, b, nb, &s); return s ? d / (double)s : d; }
    case FW_EDR: return (double)lp_edr4(a, na, b, nb, shape_n);
    default: return lp_frechet4(a, na, b, nb);
    }
}

int shape_measured(State *st, const lp_id *ids, int n, const int *occ_of, const Hold *h0, int nh0, Curve *near, int keep){
    if (n < 2 || keep <= 0) return 0;
    const Firmware *fw = st->fw;

    Hold *h = malloc(sizeof(Hold) * (size_t)(nh0 + fw->fan + 1));
    if (nh0 > 0) memcpy(h, h0, sizeof(Hold) * (size_t)nh0);
    int nh = nh0;
    int obs_in_h0 = 0;
    for (int i = 0; i < nh0; i++) {
        if (!h[i].claim && !lp_id_eq(&h[i].entity, &st->prompt) &&
            !lp_is_internal_metadata_path(st->c, h[i].path, (size_t)h[i].path_len))
            obs_in_h0++;
    }
    int allow_knn = fw->nearest > 0 && obs_in_h0 < 4 && can_spend_probes(st, 4);
    if (allow_knn) {
        int knn_k = (st->envelope && fw->nearest > 64) ? 64 : fw->nearest;
        double *pc = malloc(sizeof(double) * 4 * (size_t)n);
        uint8_t *hc = malloc((size_t)n);
        coords_of(st->pg, ids, n, pc, hc);
        st->trips++; st->work.db_probes++;
        double cen[4] = { 0 }, raw_cen[4] = { 0 }, wsum = 0.0;
        int m = 0;
        for (int k = 0; k < n; k++) {
            if (!hc[k]) continue;
            m++;
            for (int d = 0; d < 4; d++) raw_cen[d] += pc[4 * k + d];
            double w = 0.0;
            int occ = occ_of ? occ_of[k] : -1;
            if (occ < 0) {
                for (int j = 0; j < st->nocc; j++) if (lp_id_eq(&ids[k], &st->occ[j])) { occ = j; break; }
            }
            if (occ >= 0 && occ < st->nocc) {
                if (!st->composed[occ]) w = 0.0;
                else if (st->nsalience > 0 && st->salience[occ] > 0.0) w = st->salience[occ];
                else w = st->role[occ] > 0.0 ? st->role[occ] : fw->lambda;
            } else if (lp_is_uax29_word_atom_id(&ids[k])) {
                w = 1.0;
            }
            if (w > 0.0) { for (int d = 0; d < 4; d++) cen[d] += w * pc[4 * k + d]; wsum += w; }
        }
        if (m >= 2) {
            if (wsum > 0.0) { for (int d = 0; d < 4; d++) cen[d] /= wsum; }
            else { for (int d = 0; d < 4; d++) cen[d] = raw_cen[d] / m; }
            uint8_t pt[64]; size_t pl = lp_ewkb_point4(cen, pt, sizeof pt);
            Args a = { 0 }; arg_raw(&a, pt, pl); arg_i32(&a, (int32_t)knn_k);
            PGresult *q = call_st(st, LP_SQL_SHAPE_NEAREST_ENTITIES, &a);
            int nq = PQntuples(q);
            lp_id *gid = malloc(sizeof(lp_id) * (size_t)(nq ? nq : 1));
            for (int r = 0; r < nq; r++) memcpy(gid[r].b, PQgetvalue(q, r, 0), 16);
            PQclear(q); args_free(&a);
            int ng = 0; Hold *g = nq ? paths_of(st->pg, gid, nq, &ng) : NULL;
            if (nq) { st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)ng; }
            for (int i = 0; i < ng && nh < nh0 + fw->fan + 1; i++) h[nh++] = g[i];
            free(g); free(gid);
        }
        free(pc); free(hc);
    }

    lp_idmap *seen = lp_idmap_new();
    int *pick = malloc(sizeof(int) * (size_t)(nh ? nh : 1)), np_ = 0;
    lp_idmap *verts = lp_idmap_new();
    int max_cand = (st->envelope && fw->nearest > 0) ? fw->nearest : 256;
    for (int i = 0; i < nh && np_ < max_cand; i++) {
        if (h[i].claim || lp_id_eq(&h[i].entity, &st->prompt) ||
            lp_is_internal_metadata_path(st->c, h[i].path, (size_t)h[i].path_len))
            continue;
        bool f; lp_idmap_put(seen, &h[i].entity, &f);
        if (f) pick[np_++] = i;
    }
    if (np_ == 0) {
        for (int i = nh0; i < nh; i++) free(h[i].path);
        free(h); free(pick);
        lp_idmap_free(seen); lp_idmap_free(verts);
        return 0;
    }
    lp_id **cv = malloc(sizeof(lp_id *) * (size_t)np_);
    int *cn = malloc(sizeof(int) * (size_t)np_);
    for (int c = 0; c < np_; c++) {
        const Hold *x = &h[pick[c]];
        size_t nv = lp_path_ids(x->path, (size_t)x->path_len, NULL, 0);
        cv[c] = malloc(sizeof(lp_id) * (nv ? nv : 1));
        cn[c] = (int)lp_path_ids(x->path, (size_t)x->path_len, cv[c], nv);
        for (int k = 0; k < cn[c]; k++) { bool f; lp_idmap_put(verts, &cv[c][k], &f); }
    }
    for (int k = 0; k < n; k++) { bool f; lp_idmap_put(verts, &ids[k], &f); }
    size_t nv = lp_idmap_count(verts);
    if (nv > 0 && !can_spend_probes(st, 1)) {
        for (int c = 0; c < np_; c++) free(cv[c]);
        for (int i = nh0; i < nh; i++) free(h[i].path);
        free(h); free(cv); free(cn); free(pick);
        lp_idmap_free(seen); lp_idmap_free(verts);
        return 0;
    }
    double *xyz = malloc(sizeof(double) * 4 * (nv ? nv : 1));
    uint8_t *has = malloc(nv ? nv : 1);
    coords_of(st->pg, lp_idmap_keys(verts), (int)nv, xyz, has);
    if (nv > 0) { st->trips++; st->work.db_probes++; }
    double *pa = malloc(sizeof(double) * 4 * (size_t)n);
    size_t npa = 0;
    for (int k = 0; k < n; k++) {
        int64_t q = lp_idmap_find(verts, &ids[k]);
        if (q >= 0 && has[q]) { memcpy(pa + 4 * npa, xyz + 4 * q, 32); npa++; }
    }
    Curve *all = malloc(sizeof(Curve) * (size_t)(np_ ? np_ : 1));
    int na = 0;
    double *b = malloc(sizeof(double) * 4 * 4096);
    for (int c = 0; c < np_ && npa >= 2; c++) {
        int m = 0;
        for (int k = 0; k < cn[c] && m < 4096; k++) {
            int64_t q = lp_idmap_find(verts, &cv[c][k]);
            if (q >= 0 && has[q]) { memcpy(b + 4 * m, xyz + 4 * q, 32); m++; }
        }
        if (m < 2) continue;
        all[na].id = h[pick[c]].entity;
        all[na].d = shape_measure(fw->shape, fw->shape_n, pa, npa, b, (size_t)m);
        all[na].v = cv[c]; all[na].nv = cn[c]; cv[c] = NULL; na++;
    }
    qsort(all, (size_t)na, sizeof(Curve), curve_order);
    int k = 0;
    for (int i = 0; i < na; i++) {
        if (k < keep && isfinite(all[i].d)) near[k++] = all[i];
        else free(all[i].v);
    }
    for (int c = 0; c < np_; c++) free(cv[c]);
    for (int i = nh0; i < nh; i++) free(h[i].path);
    free(h); free(cv); free(cn); free(all); free(b); free(pa); free(xyz); free(has); free(pick);
    lp_idmap_free(seen); lp_idmap_free(verts);
    return k;
}

static void head_note(State *st, Cell *x, const lp_id *rel, double conf, int occ){
    int have = 0; for (int k = 0; k < x->nheads && k < CELL_HEADS; k++) have |= lp_id_eq(&x->heads[k], rel);
    if (!have) { if (x->nheads < CELL_HEADS) x->heads[x->nheads] = *rel; x->nheads++; }
    if (!st->heads) st->heads = lp_idmap_sized(sizeof(HeadStat));
    bool f; HeadStat *s = lp_idmap_at(st->heads, lp_idmap_put(st->heads, rel, &f));
    if (f) memset(s, 0, sizeof *s);
    s->strands++; s->force += conf;
    if (occ >= 0) bit_set(&s->support, occ);
}

void lp_program_context_fill(State *st, int from, int to, const int *at, int nk, const Hold *h, int nh, const int *hub, const lp_id *keys){
    if (!st->ctx_obs) st->ctx_obs = lp_idmap_new();
    if (!st->ctx_all) st->ctx_all = lp_idmap_new();
    lp_idmap *obs = st->ctx_obs; Ids ids = { 0 };
    lp_idmap **km = calloc((size_t)(nk ? nk : 1), sizeof *km);
    int *kn = calloc((size_t)(nk ? nk : 1), sizeof(int));
    for (int k = 0; k < nk; k++) {
        int active = 0; for (int i = from; i < to && !active; i++) active = (at[i - from] == k);
        if (active && !hub[2 * k + 1]) km[k] = lp_idmap_new();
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
        if (hub[2 * k + 1]) { st->ctx_hub[i] = 1; continue; }
        st->ctx[i] = km[k]; st->ctx_n[i] = kn[k];
    }
    free(km); free(kn); lp_vec_free(&ids); (void)keys;
}

void couple_ingest_holds(State *st, Field *fd, const Hold *h, int nh, const int *hub, const lp_id *keys, const int *of, int nk, const int *occ_of, int kind){
    const Firmware *fw = st->fw;
    const lp_highway *hw = lp_highway_map(NULL);
    Ids rn = { 0 };
    int key_to_occ[MAXOCC * 3];
    for (int k = 0; k < nk && k < MAXOCC * 3; k++) key_to_occ[k] = -1;

    if (kind == R_CLAIM && occ_of && nk > 0) {
        int any_prompt_occ = 0;
        for (int s = 0; s < nk && s < MAXOCC * 3; s++) {
            int o = of[s], occ = occ_of[o];
            if (occ >= 0 && occ < st->nocc) { key_to_occ[s] = occ; any_prompt_occ = 1; }
            else if (occ <= -1000) {
                int vo = -(occ + 1000);
                if (vo >= 0 && vo < st->nocc) { key_to_occ[s] = vo; any_prompt_occ = 1; }
            }
        }
        if (any_prompt_occ)
            lp_program_roles_fallback(st, h, nh, keys, key_to_occ, nk < MAXOCC * 3 ? nk : MAXOCC * 3);
    }

    int prompt_words = 0, prompt_anchors = 0;
    double c_mean_r = lp_mean_composed_role(st);
    Bits prompt_anc_mask = { 0 };
    for (int j = 0; j < st->nocc; j++) {
        if (st->composed[j] && st->role[j] > 0.0) {
            prompt_words++;
            if (lp_is_anchor_occ(st, j, c_mean_r)) {
                bit_set(&prompt_anc_mask, j);
                prompt_anchors++;
            }
        }
    }

    lp_index_internal_heads(st, h, nh);
    lp_strmap *rel_deg = lp_strmap_sized(sizeof(int));
    for (int i = 0; i < nh; i++) {
        int s = h[i].src; if (s < 0 || s >= nk || !h[i].claim || !h[i].stood) continue;
        if (lp_id_eq(&h[i].entity, &st->prompt)) continue;
        if (lp_is_internal_metadata_path(st->c, h[i].path, (size_t)h[i].path_len)) continue;
        path_into(&rn, lp_path_of(h[i].path, (size_t)h[i].path_len));
        if (rn.n < 2 || !head_read(fw, rn.v, rn.n)) continue;
        int other = lp_tuple_other(rn.v, rn.n, &keys[s]);
        if (other < 0 || lp_id_eq(&rn.v[other], &st->prompt) || lp_id_eq(&rn.v[other], &st->handle)) continue;
        lp_id rel = rn.n >= 3 ? rn.v[1] : keys[s];
        uint8_t sr_key[20];
        memcpy(sr_key, &s, 4);
        memcpy(sr_key + 4, rel.b, 16);
        bool fresh = false;
        int *cnt = lp_strmap_get(rel_deg, sr_key, 20, &fresh);
        if (fresh) *cnt = 0;
        (*cnt)++;
    }

    lp_id sense_claim[64], sense_target[64], sense_subj[64];
    int nsense = 0;

    for (int i = 0; i < nh; i++) {
        int s = h[i].src; if (s < 0 || s >= nk) continue;
        int o = of[s];
        int raw_occ = occ_of ? occ_of[o] : -1;
        int is_case_var = (raw_occ <= -1000);
        int occ = raw_occ >= 0 ? raw_occ : (is_case_var ? -(raw_occ + 1000) : -1);
        if (occ >= st->nocc) occ = -1;
        int eff_kind = (raw_occ == -2) ? R_DISCOURSE : kind;
        Bits span_sup = { 0 };
        if (occ < 0 && raw_occ != -2) {
            if (raw_occ == -1 && occ_of && lp_id_eq(&keys[s], &st->prompt)) {
                for (int j = 0; j < st->nocc; j++) if (st->composed[j]) bit_set(&span_sup, j);
            } else if (raw_occ <= -3 && raw_occ > -1000) {
                int si = -raw_occ - 3;
                if (si >= 0 && si < st->nspans) span_sup = st->span_bits[si];
            }
        }
        double hop_keep = lp_clamp01(1.0 - fw->lambda);
        double var_scale = (is_case_var && occ >= 0 && st->df_exact[occ] > 0) ? hop_keep : 1.0;
        double pull = lp_cond_series((occ >= 0 && occ < st->nocc) ? st->role[occ] : (eff_kind == R_CLAIM ? 1.0 : hop_keep), var_scale);
        if (lp_id_eq(&h[i].entity, &st->prompt)) continue;
        if (lp_is_internal_metadata_path(st->c, h[i].path, (size_t)h[i].path_len)) continue;
        if (h[i].claim) {
            if (!h[i].stood) continue;
            path_into(&rn, lp_path_of(h[i].path, (size_t)h[i].path_len));
            if (rn.n < 2) continue;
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
            int edge_lat_rel = is_lateral_hop_rel(st, &rel);
            double lat_mul = (edge_lat_rel && !has_pred_occ) ? fw->lambda : 1.0;
            double step_g = lp_cond_series(conf, lp_cond_series(lat_mul, eff_pull)) / (double)rdeg;
            int before = fd->n; Cell *x = cell(fd, &rn.v[other]);
            int is_new = (fd->n > before);
            int first_claim = (!x->has_r && !x->routes[R_CLAIM] && !x->routes[R_LAYER] && !x->routes[R_SCAN] && !x->routes[R_DISCOURSE]);
            int is_sense_edge = (rn.n >= 3 && is_lexical_sense_rel(st, &rel));
            if (is_sense_edge && (size_t)other == rn.n - 1) {
                x->bridge = 1;
                if (fw->order_witness && kind == R_CLAIM && nsense < 64) {
                    sense_claim[nsense] = h[i].entity;
                    sense_target[nsense] = rn.v[other];
                    sense_subj[nsense] = rn.v[0];
                    nsense++;
                }
            } else if (is_sense_edge && other == 0) {
                x->bridge = 0;
            }
            x->force = lp_cond_parallel(x->force, step_g);
            x->routes[eff_kind]++;
            int edge_lat = ((rn.n == 2) || edge_lat_rel) && !has_pred_occ;
            note_evidence(st, x, h[i].entity, keys[s], rel, edge_lat, has_pred_occ, conf);
            if (is_new || first_claim) x->lateral_hop = edge_lat;
            else if (!edge_lat) x->lateral_hop = 0;
            int recouple_direct = 0;
            if (raw_occ == -2) {
                for (size_t p = 0; p < rn.n; p++) {
                    if (lp_id_eq(&rn.v[p], &keys[s])) continue;
                    for (int j = 0; j < st->nocc; j++) {
                        if (((st->open.w[j >> 6] >> (j & 63)) & 1) && lp_id_eq(&rn.v[p], &st->occ[j])) {
                            bit_set(&span_sup, j);
                            recouple_direct = 1;
                        }
                    }
                    const Cell *pc = cell_find(fd, &rn.v[p]);
                    if (pc) {
                        for (int w = 0; w < MAXOCC / 64; w++) {
                            uint64_t m = pc->support.w[w] & st->open.w[w];
                            if (m) { span_sup.w[w] |= m; recouple_direct = 1; }
                        }
                    }
                }
                if (!bit_count_and(&span_sup, &span_sup)) {
                    int best_j = -1; double best_sal = -1.0;
                    for (int j = 0; j < st->nocc; j++) {
                        if (!((st->open.w[j >> 6] >> (j & 63)) & 1)) continue;
                        double sc = st->salience[j] > 0.0 ? st->salience[j] : st->role[j];
                        if (sc > best_sal) { best_sal = sc; best_j = j; }
                    }
                    if (best_j >= 0) bit_set(&span_sup, best_j);
                }
            }
            if (occ >= 0) {
                int neg = (occ < st->nocc && st->polarity[occ] < 0) ^ flip_occ;
                if (neg) bit_set(&x->neg_support, occ);
                else { bit_set(&x->support, occ); if (!edge_lat) bit_set(&x->direct_support, occ); }
            } else if (bit_count_and(&span_sup, &span_sup) > 0) {
                Bits *dst = flip_occ ? &x->neg_support : &x->support;
                for (int w = 0; w < MAXOCC / 64; w++) dst->w[w] |= span_sup.w[w];
                if (!flip_occ && !edge_lat && (raw_occ != -2 || recouple_direct)) {
                    for (int w = 0; w < MAXOCC / 64; w++) x->direct_support.w[w] |= span_sup.w[w];
                }
            }
            if (has_pred_occ) {
                for (int w = 0; w < MAXOCC / 64; w++) {
                    if (flip_occ) {
                        x->support.w[w] |= pred_nsup.w[w];
                        x->direct_support.w[w] |= pred_nsup.w[w];
                        x->neg_support.w[w] |= pred_sup.w[w];
                    } else {
                        x->support.w[w] |= pred_sup.w[w];
                        x->direct_support.w[w] |= pred_sup.w[w];
                        x->neg_support.w[w] |= pred_nsup.w[w];
                    }
                }
            }
            if (eff_pull > 0.0 && !edge_lat) head_note(st, x, &rel, step_g, occ);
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
                if (occ >= 0) {
                    int neg = (occ < st->nocc && st->polarity[occ] < 0) ^ flip_occ;
                    if (neg) bit_set(&xa->neg_support, occ);
                    else { bit_set(&xa->support, occ); if (!edge_lat) bit_set(&xa->direct_support, occ); }
                } else if (bit_count_and(&span_sup, &span_sup) > 0) {
                    Bits *dst = flip_occ ? &xa->neg_support : &xa->support;
                    for (int w = 0; w < MAXOCC / 64; w++) dst->w[w] |= span_sup.w[w];
                    if (!flip_occ && !edge_lat) {
                        for (int w = 0; w < MAXOCC / 64; w++) xa->direct_support.w[w] |= span_sup.w[w];
                    }
                }
                if (has_pred_occ) {
                    for (int w = 0; w < MAXOCC / 64; w++) {
                        xa->support.w[w] |= pred_sup.w[w];
                        if (!edge_lat) xa->direct_support.w[w] |= pred_sup.w[w];
                        xa->neg_support.w[w] |= pred_nsup.w[w];
                    }
                }
                note_evidence(st, xa, h[i].entity, keys[s], rel, edge_lat, has_pred_occ, conf);
                if (!xa->has_r || conf > lp_confidence(&xa->r, fw->k)) {
                    xa->r = h[i].r; xa->has_r = 1; xa->via = keys[s]; xa->rel = rel; xa->claim_id = h[i].entity;
                }
                if (raw_c > xa->chain_conf) xa->chain_conf = raw_c;
            }
        } else {
            Bits obs_sup = { 0 }, obs_nsup = { 0 };
            if (occ >= 0) {
                if (occ < st->nocc && st->polarity[occ] < 0) bit_set(&obs_nsup, occ);
                else bit_set(&obs_sup, occ);
            } else if (bit_count_and(&span_sup, &span_sup) > 0) {
                obs_sup = span_sup;
            }
            size_t nv = lp_path_ids(h[i].path, (size_t)h[i].path_len, NULL, 0);
            if (nv > 0) {
                lp_vec_reserve(&rn, nv);
                nv = lp_path_ids(h[i].path, (size_t)h[i].path_len, rn.v, nv);
                for (int j = 0; j < st->nocc; j++) {
                    if (!st->composed[j]) continue;
                    for (size_t q = 0; q < nv; q++) {
                        if (lp_id_eq(&rn.v[q], &st->occ[j]) ||
                            (st->has_occ_lower[j] && lp_id_eq(&rn.v[q], &st->occ_lower[j]))) {
                            if (st->polarity[j] < 0) bit_set(&obs_nsup, j);
                            else bit_set(&obs_sup, j);
                            break;
                        }
                    }
                }
            }
            int obs_anchors = prompt_anchors > 0
                ? (bit_count_and(&obs_sup, &prompt_anc_mask) + bit_count_and(&obs_nsup, &prompt_anc_mask))
                : (bit_count_and(&obs_sup, &obs_sup) + bit_count_and(&obs_nsup, &obs_nsup));
            int joint_obs = (obs_anchors >= 2);
            if ((prompt_anchors >= 2 ? prompt_anchors : prompt_words) >= 2 && !joint_obs) continue;
            if (!joint_obs && !fw->multi_tier) continue;
            int is_coord = (kind == R_CLAIM && joint_obs) ? lp_program_anchors_coordinated(st, hw) : 0;
            int before_obs = fd->n;
            Cell *x = cell(fd, &h[i].entity);
            int is_new_obs = (fd->n > before_obs);
            x->segment = 1; x->tier = h[i].tier;
            x->routes[R_CONTAIN]++;
            if (is_new_obs && (!joint_obs || is_coord)) x->lateral_hop = 1;
            else if (joint_obs && !is_coord) x->lateral_hop = 0;
            size_t plen = nv > 0 ? nv : (size_t)(obs_anchors > 0 ? obs_anchors : 1);
            double density = lp_clamp01((double)obs_anchors / (double)plen);
            double obs_g = lp_cond_series((joint_obs && !is_coord) ? 1.0 : fw->lambda, lp_cond_series(pull, density));
            x->force = lp_cond_parallel(x->force, obs_g);
            for (int w = 0; w < MAXOCC / 64; w++) {
                x->support.w[w] |= obs_sup.w[w];
                x->neg_support.w[w] |= obs_nsup.w[w];
                if (joint_obs && !is_coord) x->direct_support.w[w] |= obs_sup.w[w];
            }
        }
    }

    if (fw->nup) {
        lp_id hk[MAXOCC]; int hof[MAXOCC], nhk = 0;
        for (int k = 0; k < nk && nhk < MAXOCC; k++) {
            if (hub[2 * k] && lp_tier0_codepoint(T0, &keys[k]) < 0) { hk[nhk] = keys[k]; hof[nhk++] = of[k]; }
        }
        for (int u = 0; u < fw->nup && nhk; u++) {
            int n2 = 0;
            Hold *h2 = holds_both_scoped(st->pg, hk, nhk, &fw->id.up[u],
                st->witness_scope, st->nwitness_scope, st->witness_scoped, &n2);
            st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)n2;
            lp_index_internal_heads(st, h2, n2);
            for (int i = 0; i < n2; i++) {
                int s = h2[i].src; if (s < 0 || s >= nhk || !h2[i].claim || !h2[i].stood) continue;
                int o = hof[s], raw_occ = occ_of ? occ_of[o] : -1;
                int occ = raw_occ, is_case_var = 0;
                Bits span_sup = { 0 };
                if (raw_occ <= -1000) { occ = -raw_occ - 1000; is_case_var = 1; }
                else if (raw_occ <= -3 && raw_occ > -1000) {
                    int si = -raw_occ - 3;
                    if (si >= 0 && si < st->nspans) span_sup = st->span_bits[si];
                    occ = -1;
                }
                int eff_kind = (raw_occ == -2) ? R_DISCOURSE : kind;
                double hop_keep = lp_clamp01(1.0 - fw->lambda);
                double var_scale = (is_case_var && occ >= 0 && st->df_exact[occ] > 0) ? hop_keep : 1.0;
                double pull = lp_cond_series((occ >= 0 && occ < st->nocc) ? st->role[occ] : (eff_kind == R_CLAIM ? 1.0 : hop_keep), var_scale);
                path_into(&rn, lp_path_of(h2[i].path, (size_t)h2[i].path_len));
                if (rn.n < 2 || !head_read(fw, rn.v, rn.n)) continue;
                if (rn.n == 2 && (lp_id_eq(&rn.v[0], &st->handle) || lp_id_eq(&rn.v[1], &st->prompt))) continue;
                int other = lp_tuple_other(rn.v, rn.n, &hk[s]); if (other < 0) continue;
                lp_rating rt = h2[i].r; lp_id rel = rn.n >= 3 ? rn.v[1] : hk[s];
                double raw_c = lp_confidence(&rt, fw->k);
                double conf = lp_cond_series(raw_c, strand_weight(fw, fw->id.weigh, rn.v, (int)rn.n));
                double step_g = lp_cond_series(conf, pull) / (double)(n2 > 0 ? n2 : 1);
                Cell *x = cell(fd, &rn.v[other]);
                int is_sense_edge = (rn.n >= 3 && is_lexical_sense_rel(st, &rel));
                if (is_sense_edge && (size_t)other == rn.n - 1) {
                    x->bridge = 1;
                    if (fw->order_witness && kind == R_CLAIM && nsense < 64) {
                        sense_claim[nsense] = h2[i].entity;
                        sense_target[nsense] = rn.v[other];
                        sense_subj[nsense] = rn.v[0];
                        nsense++;
                    }
                } else if (is_sense_edge && other == 0) {
                    x->bridge = 0;
                }
                x->force = lp_cond_parallel(x->force, step_g); x->routes[eff_kind]++;
                int edge_lat = (rn.n == 2) || is_lateral_hop_rel(st, &rel);
                note_evidence(st, x, h2[i].entity, hk[s], rel, edge_lat, 0, conf);
                if (occ >= 0) {
                    int neg = (occ < st->nocc && st->polarity[occ] < 0) ^ is_neg_rel(st, &rel);
                    if (neg) bit_set(&x->neg_support, occ);
                    else { bit_set(&x->support, occ); if (!edge_lat) bit_set(&x->direct_support, occ); }
                } else if (bit_count_and(&span_sup, &span_sup) > 0) {
                    for (int w = 0; w < MAXOCC / 64; w++) {
                        x->support.w[w] |= span_sup.w[w];
                        if (!edge_lat) x->direct_support.w[w] |= span_sup.w[w];
                    }
                }
                if (pull > 0.0) head_note(st, x, &rel, step_g, occ);
                if (!x->has_r || conf > lp_confidence(&x->r, fw->k)) { x->r = rt; x->has_r = 1; x->via = hk[s]; x->rel = rel; x->claim_id = h2[i].entity; }
                if (raw_c > x->chain_conf) x->chain_conf = raw_c;
            }
            holds_free(h2, n2);
        }
    }

    if (fw->order_witness && nsense >= 1 && st->pg && can_spend_probes(st, 3)) {
        Claim sc[64];
        for (int k = 0; k < nsense; k++) {
            memset(&sc[k], 0, sizeof sc[k]);
            sc[k].id = sense_claim[k];
            sc[k].part = &sense_subj[k];
            sc[k].np = 1;
        }
        positions_of(st->pg, sc, nsense);
        st->trips += 2; st->work.db_probes += 2;
        for (int k = 0; k < nsense; k++) {
            if (sc[k].position > 0) {
                Cell *sx = cell_find(fd, &sense_target[k]);
                if (sx) {
                    if (!sx->best_pos || sc[k].position < sx->best_pos) sx->best_pos = sc[k].position;
                    if (sc[k].position > 1) {
                        double pdecay = 1.0 / (double)sc[k].position;
                        sx->force = lp_cond_series(sx->force, pdecay);
                        sx->chain_conf = lp_cond_series(sx->chain_conf, pdecay);
                    }
                }
            }
        }
    }
    lp_strmap_free(rel_deg);
    lp_vec_free(&rn);

    if (kind == R_CLAIM && occ_of && nk > 0) {
        int at[MAXOCC]; for (int i = 0; i < st->nocc; i++) at[i] = -1;
        for (int i = 0; i < st->nocc; i++) {
            if (!st->composed[i] || st->role[i] <= 0.0) continue;
            for (int k = 0; k < nk; k++) if (lp_id_eq(&keys[k], &st->occ[i])) { at[i] = k; break; }
            if (at[i] < 0 && st->has_occ_lower[i]) {
                for (int k = 0; k < nk; k++) if (lp_id_eq(&keys[k], &st->occ_lower[i])) { at[i] = k; break; }
            }
        }
        lp_program_context_fill(st, 0, st->nocc, at, nk, h, nh, hub, keys);
        walk_seed_holds(st, keys, nk, h, nh, hub);
    }
}

int couple(State *st, Field *fd, const lp_id *ids, int n, const int *occ_of, int kind, Curve *near, int keep){
    if (!n) return 0;
    const Firmware *fw = st->fw;
    if (!getenv("LAPLACE_COUPLE_SQL")) {
        lp_id *keys = malloc(sizeof(lp_id) * (size_t)n);
        int *of = malloc(sizeof(int) * (size_t)n), nk = 0;
        for (int o = 0; o < n; o++) {
            if (occ_of && occ_of[o] >= 0 && occ_of[o] < st->nocc && !st->composed[occ_of[o]]) continue;
            keys[nk] = ids[o]; of[nk++] = o;
        }
        int *hub = malloc(sizeof(int) * 2 * (size_t)(nk ? nk : 1)), nh = 0;
        Hold *h = nk ? holds_capped_scoped(st->pg, keys, nk, fw->fan, 1, 3,
            st->witness_scope, st->nwitness_scope, st->witness_scoped, hub, &nh) : NULL;
        if (nk) { st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nh; }
        couple_ingest_holds(st, fd, h, nh, hub, keys, of, nk, occ_of, kind);
        int nn = keep > 0 ? shape_measured(st, ids, n, occ_of, h, nh, near, keep) : 0;
        holds_free(h, nh); free(hub); free(keys); free(of);
        return nn;
    }
    if (st->witness_scoped && st->nwitness_scope <= 0) return 0;
    Args a = { 0 };
    arg_ids(&a, ids, (size_t)n); arg_i64(&a, (int64_t)fw->fan); arg_refused(&a);
    arg_i16(&a, (int16_t)(keep > 0 ? fw->shape : -1)); arg_f64_bin(&a, fw->shape_n);
    arg_i32(&a, (int32_t)(keep > 0 ? keep + 1 : keep));
    if (st->witness_scoped) arg_ids(&a, st->witness_scope, (size_t)st->nwitness_scope);
    PGresult *q = call_st(st, st->witness_scoped ? LP_SQL_COUPLE_SCOPED : LP_SQL_COUPLE, &a);
    int *held = calloc((size_t)n + 1, sizeof(int)), nn = 0;
    for (int r = 0; r < PQntuples(q); r++) if (col_i16(q, r, 2) == 0) { int o = col_i32(q, r, 1); if (o >= 1 && o <= n) held[o - 1]++; }
    static const int OC[] = { 2, 1, 9, 0, 6, 7 };
    int *ord = rows_in_order(q, OC, 6);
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
        Cell *x = cell(fd, id);
        if (route == 1) {
            x->segment = 1; x->tier = col_i16(q, r, 8);
            x->force = lp_cond_parallel(x->force, lp_cond_series(fw->lambda, pull));
            x->routes[R_CONTAIN]++;
            if (occ >= 0) bit_set(&x->support, occ);
            continue;
        }
        lp_rating rt = col_rating(q, r, 3); lp_id part[3] = { *col_id(q, r, 6), *col_id(q, r, 7), *id };
        double conf = lp_cond_series(lp_confidence(&rt, fw->k), strand_weight(fw, fw->id.weigh, part, 3));
        x->force = lp_cond_parallel(x->force, lp_cond_series(conf, pull));
        x->routes[kind]++; if (occ >= 0) bit_set(&x->support, occ);
        if (o >= 0 && held[o] > fw->fan) x->hub = 1;
        if (!x->has_r || conf > lp_confidence(&x->r, fw->k)) {
            lp_id cid = {{0}};
            if (lp_id_eq(&part[0], &part[1])) { lp_id p2[2] = { part[0], part[2] }; lp_id_compose(p2, 2, &cid); }
            else lp_id_compose(part, 3, &cid);
            x->r = rt; x->has_r = 1; x->via = part[0]; x->rel = part[1]; x->claim_id = cid;
        }
    }
    PQclear(q); args_free(&a); free(held); free(ord);
    return nn;
}

int follows(State *st, Next *out, int cap){
    if (st->witness_scoped && st->nwitness_scope <= 0) return 0;
    int from = st->ntraj > 24 ? st->ntraj - 24 : 0, n = st->ntraj - from;
    if (n <= 0) return 0;
    Args a = { 0 };
    arg_ids(&a, st->traj + from, (size_t)n);
    arg_i64(&a, (int64_t)st->fw->fan);
    if (st->witness_scoped) arg_ids(&a, st->witness_scope, (size_t)st->nwitness_scope);
    PGresult *q = call_st(st, st->witness_scoped ? LP_SQL_FORWARD_SUFFIX_SCOPED : LP_SQL_FORWARD_SUFFIX, &a);
    int m = 0; lp_idmap *seen = lp_idmap_new();
    for (int r = 0; r < PQntuples(q) && m < cap; r++) {
        int len = col_i32(q, r, 1) - col_i32(q, r, 0) + 1;
        bool fresh; lp_idmap_put(seen, col_id(q, r, 2), &fresh); if (!fresh) continue;
        out[m].id = *col_id(q, r, 2); out[m].times = (long)col_i64(q, r, 3); out[m].len = len; m++;
    }
    lp_idmap_free(seen); PQclear(q); args_free(&a);
    return m;
}

int shape_near(State *st, const lp_id *ids, int n, Curve *near, int keep){
    if (n < 2 || keep <= 0) return 0;
    const Firmware *fw = st->fw;
    if (!getenv("LAPLACE_COUPLE_SQL")) {
        lp_id *keys = malloc(sizeof(lp_id) * (size_t)n); int nk = 0;
        for (int i = 0; i < n; i++) if (lp_tier0_codepoint(T0, &ids[i]) < 0) keys[nk++] = ids[i];
        int *hub = malloc(sizeof(int) * 2 * (size_t)(nk ? nk : 1)), nh = 0;
        Hold *h = nk ? holds_capped_scoped(st->pg, keys, nk, fw->fan, 0, 2,
            st->witness_scope, st->nwitness_scope, st->witness_scoped, hub, &nh) : NULL;
        if (nk) { st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nh; }
        int k = shape_measured(st, ids, n, NULL, h, nh, near, keep);
        holds_free(h, nh); free(hub); free(keys);
        return k;
    }
    if (st->witness_scoped && st->nwitness_scope <= 0) return 0;
    Args a = { 0 }; arg_ids(&a, ids, (size_t)n); arg_i64(&a, (int64_t)fw->fan); arg_refused(&a);
    arg_i16(&a, (int16_t)fw->shape); arg_f64_bin(&a, fw->shape_n); arg_i32(&a, (int32_t)(keep + 4));
    if (st->witness_scoped) arg_ids(&a, st->witness_scope, (size_t)st->nwitness_scope);
    PGresult *q = call_st(st, st->witness_scoped ? LP_SQL_COUPLE_SCAN_SCOPED : LP_SQL_COUPLE_SCAN, &a);
    int m = PQntuples(q), nn = 0;
    Curve *all = malloc(sizeof(Curve) * (size_t)(m ? m : 1));
    for (int r = 0; r < m; r++) {
        const lp_id *id = col_id(q, r, 0); if (lp_id_eq(id, &st->prompt)) continue;
        Curve *c = &all[nn++]; c->id = *id; c->d = col_f64(q, r, 9);
        const uint8_t *v = (const uint8_t *)PQgetvalue(q, r, 10); size_t vl = (size_t)PQgetlength(q, r, 10), na = lp_pg_ids_read(v, vl, NULL, 0);
        c->v = malloc(sizeof(lp_id) * (na ? na : 1)); c->nv = (int)lp_pg_ids_read(v, vl, c->v, na);
    }
    qsort(all, (size_t)nn, sizeof(Curve), curve_order);
    int k = nn < keep ? nn : keep;
    for (int i = 0; i < k; i++) near[i] = all[i];
    for (int i = k; i < nn; i++) free(all[i].v);
    free(all); PQclear(q); args_free(&a);
    return k;
}

void context(State *st, int from, int to){
    lp_id keys[MAXOCC]; int at[MAXOCC], nk = 0;
    for (int i = from; i < to; i++) {
        if (st->ctx[i] || st->ctx_hub[i]) continue;
        st->ctx[i] = NULL; st->ctx_n[i] = 0; st->ctx_hub[i] = 0; at[i - from] = -1;
        if (!st->composed[i] || st->role[i] <= 0.0) continue;
        int dup = -1; for (int j = 0; j < from && dup < 0; j++) if (lp_id_eq(&st->occ[j], &st->occ[i]) && (st->ctx[j] || st->ctx_hub[j])) dup = j;
        if (dup >= 0) { st->ctx[i] = st->ctx[dup]; st->ctx_n[i] = st->ctx_n[dup]; st->ctx_hub[i] = st->ctx_hub[dup]; continue; }
        int k = -1; for (int z = 0; z < nk; z++) if (lp_id_eq(&keys[z], &st->occ[i])) k = z;
        if (k < 0) { keys[nk] = st->occ[i]; k = nk++; }
        at[i - from] = k;
    }
    if (!nk) return;
    int *hub = malloc(sizeof(int) * 2 * (size_t)nk), nh = 0;
    Hold *h = holds_capped_scoped(st->pg, keys, nk, st->fw->fan, 0, 2,
        st->witness_scope, st->nwitness_scope, st->witness_scoped, hub, &nh);
    st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nh;
    lp_program_context_fill(st, from, to, at, nk, h, nh, hub, keys);
    holds_free(h, nh); free(hub);
}

int beside_grounds(const State *st, int i, const lp_id *id){
    int c = beside(st, i, id); if (c < 2 || !st->ctx_n[i] || !st->ctx_total) return 0;
    int64_t k = lp_idmap_find(st->ctx_all, id);
    double base = k < 0 ? 0.0 : (double)*lp_idmap_value(st->ctx_all, (size_t)k) / st->ctx_total;
    return base > 0.0 && ((double)c / st->ctx_n[i]) >= st->fw->lift * base;
}

void lp_program_couple_joint_anchors(State *st, Field *fd, double elect_horizon){
    const Firmware *fw = st->fw;
    double mean_anc_r = lp_mean_composed_role(st);
    int anc[MAXOCC], nanc = 0;
    for (int i = 0; i < st->nocc && nanc < MAXOCC; i++) {
        if (!st->composed[i] || st->role[i] <= 0.0) continue;
        if (!lp_is_anchor_occ(st, i, mean_anc_r)) continue;
        int dup = 0;
        for (int k = 0; k < nanc && !dup; k++) dup = lp_id_eq(&st->occ[anc[k]], &st->occ[i]);
        if (!dup) anc[nanc++] = i;
    }
    for (int a = 1; a < nanc; a++) {
        int cur = anc[a], p = a;
        double w_cur = st->role[cur] * (st->salience[cur] > 0.0 ? st->salience[cur] : 1e-6);
        while (p > 0) {
            int prev = anc[p - 1];
            double w_prev = st->role[prev] * (st->salience[prev] > 0.0 ? st->salience[prev] : 1e-6);
            if (!(w_cur > w_prev)) break;
            anc[p] = prev; p--;
        }
        anc[p] = cur;
    }
    int first_anc_occ = -1, last_anc_occ = -1;
    for (int a = 0; a < nanc; a++) {
        if (first_anc_occ < 0 || anc[a] < first_anc_occ) first_anc_occ = anc[a];
        if (anc[a] > last_anc_occ) last_anc_occ = anc[a];
    }
    /* A coordinated list may share a relation. Preserve pair probes when
     * there are additional anchors that could bind the separate operands. */
    if (nanc < 2 || (nanc == 2 && lp_program_prompt_anchors_coordinated(st, lp_highway_map(NULL), first_anc_occ, last_anc_occ)))
        return;

    lp_id anc_forms[MAXOCC][8];
    int nanc_forms[MAXOCC];
    uint32_t anc_cps[MAXOCC][32];
    int nanc_cps[MAXOCC];
    memset(nanc_forms, 0, sizeof nanc_forms);
    memset(nanc_cps, 0, sizeof nanc_cps);
    if (st->prompt_text) {
        for (int ai = 0; ai < nanc; ai++) {
            int oi = anc[ai];
            size_t off = st->occ_off[oi], slen = st->occ_len[oi], pos = 0;
            if (slen == 0 || off + slen > st->prompt_len) continue;
            uint32_t first_cp = 0;
            size_t p0_ = 0;
            if (oi > 0 && lp_utf8_next(st->prompt_text + off, slen, &p0_, &first_cp) &&
                (u_isupper((UChar32)first_cp) || u_istitle((UChar32)first_cp)))
                continue;
            while (pos < slen && nanc_cps[oi] < 32) {
                uint32_t cp = 0;
                if (!lp_utf8_next(st->prompt_text + off, slen, &pos, &cp)) break;
                anc_cps[oi][nanc_cps[oi]++] = (uint32_t)u_foldCase((UChar32)cp, U_FOLD_CASE_DEFAULT);
            }
        }
    }
    if (fd->n > 0 && fw->nsense_predicate > 2) {
        const lp_id *lemma_rel = &fw->id.sense_rel[2];
        for (int z = 0; z < fd->n; z++) {
            const Cell *lx = &fd->c[z];
            if (!lx->has_r || !lp_id_eq(&lx->rel, lemma_rel)) continue;
            for (int ai = 0; ai < nanc; ai++) {
                int oi = anc[ai];
                if (nanc_forms[oi] >= 8) continue;
                if (!((lx->support.w[oi >> 6] >> (oi & 63)) & 1)) continue;
                if (!lp_id_eq(&lx->via, &st->occ[oi]) &&
                    !(st->has_occ_lower[oi] && lp_id_eq(&lx->via, &st->occ_lower[oi])))
                    continue;
                anc_forms[oi][nanc_forms[oi]++] = lx->id;
            }
        }
    }

    typedef struct { int count, last_r, best_sup_hits; double attn, best_sup_w; Bits sup; lp_id paths[2]; } TrajVote;
    lp_idmap *voted_paths = lp_idmap_new();
    lp_idmap *vmap = lp_idmap_sized(sizeof(TrajVote));
    Ids prn = { 0 };
    int max_piv = (nanc >= 4) ? 3 : ((nanc >= 3) ? 2 : 1);
    int vote_seq = 0;
    for (int piv = 0; piv < max_piv && piv + 1 < nanc && can_spend_probes(st, 2); piv++) {
        int npartners = nanc - (piv + 1);
        if (npartners > 4) npartners = 4;
        lp_id pkeys[4];
        for (int pi = 0; pi < npartners; pi++) pkeys[pi] = st->occ[anc[piv + 1 + pi]];
        int npair = 0;
        Hold *ph = holds_both_capped_scoped(st->pg, pkeys, npartners, &st->occ[anc[piv]], fw->fan,
            st->witness_scope, st->nwitness_scope, st->witness_scoped, &npair);
        st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)npair;
        lp_index_internal_heads(st, ph, npair);
        lp_idmap *pwords = NULL;
        if (st->rd && npair > 0 && can_spend_probes(st, 1)) {
            pwords = lp_idmap_new();
            for (int r = 0; r < npair && lp_idmap_count(pwords) < 1024; r++) {
                if (ph[r].claim) continue;
                path_into(&prn, lp_path_of(ph[r].path, (size_t)ph[r].path_len));
                if (prn.n < 3 || prn.n > 128) continue;
                for (size_t k = 0; k < prn.n && lp_idmap_count(pwords) < 1024; k++) {
                    if (lp_tier0_codepoint(T0, &prn.v[k]) < 0)
                        lp_idmap_put(pwords, &prn.v[k], NULL);
                }
            }
            if (lp_idmap_count(pwords) > 0)
                reader_prefetch_direct(st->rd, lp_idmap_keys(pwords), lp_idmap_count(pwords));
        }
        for (int r = 0; r < npair; r++, vote_seq++) {
            if (ph[r].src < 0 || ph[r].src >= npartners) continue;
            int piv_occ = anc[piv];
            int p_occ = anc[piv + 1 + ph[r].src];
            if (lp_id_eq(&ph[r].entity, &st->prompt) || lp_is_internal_metadata_path(st->c, ph[r].path, (size_t)ph[r].path_len)) continue;
            if (ph[r].claim) {
                if (!ph[r].stood) continue;
                path_into(&prn, lp_path_of(ph[r].path, (size_t)ph[r].path_len));
                if (prn.n < 3 || !head_read(fw, prn.v, prn.n)) continue;
                int predicate = lp_match_prompt_predicate_occ(st, prn.v, prn.n, NULL, NULL, NULL);
                if (!predicate && is_lateral_hop_rel(st, &prn.v[1])) continue;
                double sc = lp_cond_series(lp_confidence(&ph[r].r, fw->k), strand_weight(fw, fw->id.weigh, prn.v, (int)prn.n));
                double pair_pull = lp_cond_parallel(st->role[piv_occ], st->role[p_occ]);
                for (size_t p = 0; p < prn.n; p++) {
                    if (p == 1 || lp_id_eq(&prn.v[p], &st->occ[piv_occ]) || lp_id_eq(&prn.v[p], &st->occ[p_occ]) || lp_id_eq(&prn.v[p], &st->prompt)) continue;
                    Cell *x = cell(fd, &prn.v[p]);
                    x->layer = 0; x->lateral_hop = 0;
                    x->force = lp_cond_parallel(x->force, lp_cond_series(sc, pair_pull));
                    note_evidence(st, x, ph[r].entity, st->occ[piv_occ], prn.v[1], 0, predicate, sc);
                    x->routes[R_CLAIM]++;
                    bit_set(&x->support, piv_occ); bit_set(&x->support, p_occ);
                    bit_set(&x->direct_support, piv_occ); bit_set(&x->direct_support, p_occ);
                    if (!x->has_r || sc > lp_confidence(&x->r, fw->k)) {
                        x->r = ph[r].r; x->has_r = 1; x->rel = prn.v[1]; x->via = st->occ[piv_occ]; x->claim_id = ph[r].entity;
                    }
                }
                continue;
            }
            Cell *x = cell(fd, &ph[r].entity);
            x->layer = 0; x->lateral_hop = 0; x->segment = 1; x->tier = ph[r].tier;
            path_into(&prn, lp_path_of(ph[r].path, (size_t)ph[r].path_len));
            size_t plen = prn.n;
            double dens = lp_clamp01(2.0 / (double)(plen >= 2 ? plen : 2));
            double pair_pull = lp_cond_parallel(st->role[piv_occ], st->role[p_occ]);
            x->force = lp_cond_parallel(x->force, lp_cond_series(dens, pair_pull));
            x->routes[R_CONTAIN]++;
            bit_set(&x->support, piv_occ); bit_set(&x->support, p_occ);
            bit_set(&x->direct_support, piv_occ); bit_set(&x->direct_support, p_occ);
            if (plen >= 3 && plen <= 128) {
                int p0 = -1, p1 = -1;
                for (size_t k = 0; k < plen; k++) {
                    if (p0 < 0 && lp_id_eq(&prn.v[k], &st->occ[piv_occ])) p0 = (int)k;
                    if (p1 < 0 && lp_id_eq(&prn.v[k], &st->occ[p_occ])) p1 = (int)k;
                }
                if (p0 >= 0 && p1 >= 0 && abs(p0 - p1) <= 16) {
                    /* The same path may be returned for multiple anchor pairs. */
                    bool first_path;
                    lp_idmap_put(voted_paths, &ph[r].entity, &first_path);
                    if (!first_path) continue;
                    Bits traj_sup; memset(&traj_sup, 0, sizeof traj_sup);
                    double traj_w = 0.0;
                    for (int oi = 0; oi < st->nocc; oi++) {
                        if (!st->composed[oi] || !lp_is_anchor_occ(st, oi, mean_anc_r)) continue;
                        for (size_t k = 0; k < plen; k++) {
                            int m_hit = lp_id_eq(&prn.v[k], &st->occ[oi]) ||
                                        (st->has_occ_lower[oi] && lp_id_eq(&prn.v[k], &st->occ_lower[oi]));
                            for (int mi = 0; !m_hit && mi < nanc_forms[oi]; mi++)
                                m_hit = lp_id_eq(&prn.v[k], &anc_forms[oi][mi]);
                            if (!m_hit && pwords && nanc_cps[oi] >= 4 && lp_idmap_find(pwords, &prn.v[k]) >= 0) {
                                lp_id wcp[32];
                                size_t nwcp = reader_parts(st->rd, &prn.v[k], wcp, 32);
                                if (nwcp >= 4 && nwcp <= 32) {
                                    int min_l = (int)nwcp < nanc_cps[oi] ? (int)nwcp : nanc_cps[oi];
                                    int max_l = (int)nwcp > nanc_cps[oi] ? (int)nwcp : nanc_cps[oi];
                                    int max_diff = (min_l >= 5) ? 2 : 1;
                                    if (max_l > min_l && max_l - min_l <= max_diff) {
                                        int com = 0;
                                        for (; com < min_l; com++) {
                                            int64_t vcp = lp_tier0_codepoint(T0, &wcp[com]);
                                            if (vcp < 0 || (uint32_t)u_foldCase((UChar32)vcp, U_FOLD_CASE_DEFAULT) != anc_cps[oi][com]) break;
                                        }
                                        if (com == min_l) m_hit = 1;
                                    }
                                }
                            }
                            if (m_hit) {
                                if (!((traj_sup.w[oi >> 6] >> (oi & 63)) & 1)) {
                                    bit_set(&traj_sup, oi);
                                    bit_set(&x->support, oi);
                                    bit_set(&x->direct_support, oi);
                                    traj_w += st->role[oi];
                                }
                                break;
                            }
                        }
                    }
                    for (size_t k = 0; k < plen; k++) {
                        if (lp_tier0_codepoint(T0, &prn.v[k]) >= 0) continue;
                        int skip_occ = lp_id_eq(&prn.v[k], &st->prompt) || lp_id_eq(&prn.v[k], &st->handle);
                        for (int oi = 0; oi < st->nocc && !skip_occ; oi++) {
                            skip_occ = lp_id_eq(&prn.v[k], &st->occ[oi]) ||
                                       (st->has_occ_lower[oi] && lp_id_eq(&prn.v[k], &st->occ_lower[oi]));
                        }
                        if (skip_occ) continue;
                        int d0 = abs((int)k - p0), d1 = abs((int)k - p1);
                        int gap = d0 < d1 ? d0 : d1;
                        bool fresh = false;
                        TrajVote *tv = lp_idmap_at(vmap, lp_idmap_put(vmap, &prn.v[k], &fresh));
                        if (fresh) { memset(tv, 0, sizeof *tv); tv->last_r = -1; }
                        if (tv->last_r != vote_seq) {
                            tv->last_r = vote_seq;
                            tv->count++;
                            tv->attn += dens / (1.0 + (double)gap);
                            if (traj_w > tv->best_sup_w) {
                                tv->best_sup_w = traj_w;
                                tv->sup = traj_sup;
                                tv->best_sup_hits = 1;
                                tv->paths[0] = ph[r].entity;
                            } else if (traj_w == tv->best_sup_w && !memcmp(&tv->sup, &traj_sup, sizeof traj_sup)) {
                                if (tv->best_sup_hits == 1) tv->paths[1] = ph[r].entity;
                                tv->best_sup_hits++;
                            }
                        }
                    }
                }
            }
        }
        if (pwords) lp_idmap_free(pwords);
        holds_free(ph, npair);
    }
    size_t nvm = lp_idmap_count(vmap);
    if (nvm > 0 && can_spend_probes(st, 2)) {
        typedef struct { lp_id id; int count; double attn, score; Bits sup; } TopV;
        TopV topv[32]; int ntopv = 0;
        for (size_t vi = 0; vi < nvm; vi++) {
            const TrajVote *tv = lp_idmap_at(vmap, vi);
            if (tv->count < 2 || tv->best_sup_hits < 2) continue;
            const lp_id *vid = lp_idmap_key(vmap, vi);
            int pos;
            if (ntopv < 32) pos = ntopv++;
            else { if (tv->attn <= topv[31].attn) continue; pos = 31; }
            topv[pos] = (TopV){ *vid, tv->count, tv->attn, 0.0, tv->sup };
            while (pos > 0 && topv[pos].attn > topv[pos - 1].attn) {
                TopV tmp = topv[pos]; topv[pos] = topv[pos - 1]; topv[pos - 1] = tmp; pos--;
            }
        }
        if (ntopv > 0) {
            lp_id vids[32]; uint64_t vmask[32]; uint8_t vhm[32];
            for (int vi = 0; vi < ntopv; vi++) vids[vi] = topv[vi].id;
            entity_masks_of(st->pg, vids, ntopv, vmask, vhm);
            st->trips++; st->work.db_probes++;
            int nvsal = 0;
            LpSalienceRow *vsal = salience_df_of(st->pg, vids, ntopv, &nvsal);
            st->trips++; st->work.db_probes++;
            const lp_highway *vhw = lp_highway_map(NULL);
            const lp_bank *role_bk = NULL;
            if (vhw && fw->role_by[0]) {
                char bn[96]; size_t bi = 0;
                for (; fw->role_by[bi] && bi + 1 < sizeof bn; bi++) {
                    unsigned char ch = (unsigned char)fw->role_by[bi];
                    bn[bi] = (ch >= 'A' && ch <= 'Z') ? (char)(ch + 'a' - 'A') : (char)ch;
                }
                bn[bi] = 0;
                role_bk = lp_highway_bank(vhw, bn);
            }
            double mean_fw_role = lp_clamp01(1.0 - fw->lambda);
            if (fw->nrole > 0) {
                double rsum = 0.0;
                for (int z = 0; z < fw->nrole; z++) rsum += fw->role[z];
                mean_fw_role = rsum / (double)fw->nrole;
            }
            for (int vi = 0; vi < ntopv; vi++) {
                double role_w = mean_fw_role;
                if (role_bk && vhm[vi] && (vmask[vi] & lp_mask_field(role_bk))) {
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
                double ib = 0.0; int64_t vdf = 0;
                for (int sr = 0; sr < nvsal; sr++) {
                    if (lp_id_eq(&vsal[sr].id, &topv[vi].id)) { ib = vsal[sr].info_bits; vdf = vsal[sr].df; break; }
                }
                if (role_w >= mean_fw_role && ib > 0.0 && vdf > 0 && (elect_horizon <= 0.0 || ib >= elect_horizon)) {
                    double attn_c = topv[vi].attn / (1.0 + topv[vi].attn);
                    double ib_c = st->max_info_bits > ib ? lp_clamp01(ib / st->max_info_bits) : 1.0;
                    topv[vi].score = lp_cond_series(attn_c, lp_cond_series(ib_c, role_w));
                }
            }
            free(vsal);
            for (int a = 1; a < ntopv; a++) {
                TopV cur = topv[a]; int p = a;
                while (p > 0 && topv[p - 1].score < cur.score) { topv[p] = topv[p - 1]; p--; }
                topv[p] = cur;
            }
            for (int vi = 0; vi < ntopv && vi < 8; vi++) {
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
                for (int w = 0; w < MAXOCC / 64; w++) {
                    x->support.w[w] |= topv[vi].sup.w[w];
                    x->direct_support.w[w] |= topv[vi].sup.w[w];
                }
            }
        }
    }
    lp_idmap_free(voted_paths);
    lp_idmap_free(vmap);
    lp_vec_free(&prn);
}
