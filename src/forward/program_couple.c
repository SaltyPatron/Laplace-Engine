/* Forward stage COUPLE: indexed container/claim coupling, 4D trajectory shape metrics, continuations, and context. */
#include "program_internal.h"
#include "program_joint.h"
#include "laplace/geometry.h"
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
    for (int i = 0; i < count; i++) {
        const Hold *h = &holds[i];
        if (!h->claim || !h->stood || !h->path || h->path_len <= 0) continue;
        lp_path path = lp_path_of(h->path, (size_t)h->path_len);
        lp_claim_parts parts;
        if (!lp_claim_decode(path,&parts) || !parts.has_relation) continue;
        lp_id id=parts.rel;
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
    lp_sort(o, (size_t)n, sizeof(int), row_cmp);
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

static int shape_measured(State *st, const lp_id *ids, int n, const int *occ_of, const Hold *h0, int nh0, Curve **result){
    *result = NULL;
    if (n < 2) return 0;
    const Firmware *fw = st->fw;

    Hold *h = malloc(sizeof(Hold) * (size_t)(nh0 ? nh0 : 1));
    if (nh0 > 0) memcpy(h, h0, sizeof(Hold) * (size_t)nh0);
    int nh = nh0;
    int allow_knn = fw->nearest > 0 && !envelope_hit(st);
    if (allow_knn) {
        /* GiST nomination width belongs to the active firmware. */
        int knn_k = fw->nearest;
        double *pc = malloc(sizeof(double) * 4 * (size_t)n);
        uint8_t *hc = malloc((size_t)n);
        program_coords(st, ids, n, pc, hc);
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
        if (m >= 2 && require_probes(st,1)) {
            if (wsum > 0.0) { for (int d = 0; d < 4; d++) cen[d] /= wsum; }
            else { for (int d = 0; d < 4; d++) cen[d] = raw_cen[d] / m; }
            uint8_t pt[64]; size_t pl = lp_ewkb_point4(cen, pt, sizeof pt);
            Args a = { 0 }; arg_raw(&a, pt, pl); arg_i32(&a, (int32_t)knn_k);
            PGresult *q = call_st(st, LP_SQL_SHAPE_NEAREST_ENTITIES, &a);
            int nq = PQntuples(q);
            lp_id *gid = malloc(sizeof(lp_id) * (size_t)(nq ? nq : 1));
            for (int r = 0; r < nq; r++) memcpy(gid[r].b, PQgetvalue(q, r, 0), 16);
            PQclear(q); args_free(&a);
            int ng = 0;
            bool read_paths=nq && require_probes(st,1);
            Hold *g = read_paths ? paths_of(st->pg, gid, nq, &ng) : NULL;
            if (read_paths) { st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)ng; }
            if (ng > 0) {
                h = realloc(h, sizeof(Hold) * ((size_t)nh + ng));
                memcpy(h + nh, g, sizeof(Hold) * (size_t)ng);
                nh += ng;
            }
            free(g); free(gid);
        }
        free(pc); free(hc);
    }

    lp_idmap *seen = lp_idmap_new();
    int *pick = malloc(sizeof(int) * (size_t)(nh ? nh : 1)), np_ = 0;
    lp_idmap *verts = lp_idmap_new();
    /* nearest governs the GiST request. It cannot cut off trajectories
     * already admitted through indexed containment. */
    for (int i = 0; i < nh; i++) {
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
    if (envelope_hit(st)) {
        for (int c = 0; c < np_; c++) free(cv[c]);
        for (int i = nh0; i < nh; i++) free(h[i].path);
        free(h); free(cv); free(cn); free(pick);
        lp_idmap_free(seen); lp_idmap_free(verts);
        return 0;
    }
    double *xyz = malloc(sizeof(double) * 4 * (nv ? nv : 1));
    uint8_t *has = malloc(nv ? nv : 1);
    program_coords(st, lp_idmap_keys(verts), (int)nv, xyz, has);
    double *pa = malloc(sizeof(double) * 4 * (size_t)n);
    size_t npa = 0;
    for (int k = 0; k < n; k++) {
        int64_t q = lp_idmap_find(verts, &ids[k]);
        if (q >= 0 && has[q]) { memcpy(pa + 4 * npa, xyz + 4 * q, 32); npa++; }
    }
    Curve *all = malloc(sizeof(Curve) * (size_t)(np_ ? np_ : 1));
    int na = 0;
    /* Only immutable coordinate buffers and the ID lookup are shared.
     * Workers publish to disjoint candidate slots. Preserve input order
     * for compaction and the same stable distance/identity ordering. */
    int workers=0;
    /* Missing coordinates invalidate a trajectory. Closing a gap would
     * compare a different sequence under the original identity. */
    if (npa>=2 && npa==(size_t)n) {
        int requested=omp_get_max_threads();
        if (requested>np_) requested=np_;
        #pragma omp parallel num_threads(requested) reduction(+:workers)
        {
            double *b=NULL;
            size_t capacity=0;
            int active=0;
            #pragma omp for schedule(static)
            for (int c=0;c<np_;c++) {
                active=1;
                all[c].v=NULL;
                lp_reserve((void **)&b,&capacity,(size_t)cn[c],4*sizeof *b);
                size_t m=0;
                for (int i=0;i<cn[c];i++) {
                    int64_t q=lp_idmap_find(verts,&cv[c][i]);
                    if (q>=0 && has[q]) { memcpy(b+4*m,xyz+4*q,32); m++; }
                }
                if (m<2 || m!=(size_t)cn[c]) continue;
                all[c].id=h[pick[c]].entity;
                all[c].d=shape_measure(fw->shape,fw->shape_n,pa,npa,b,m);
                all[c].v=cv[c]; all[c].nv=cn[c]; cv[c]=NULL;
            }
            workers+=active;
            lp_free(b);
        }
        for (int c=0;c<np_;c++) if (all[c].v) all[na++]=all[c];
    }
    if (st->trace_out) fprintf(st->trace_out,"CURVES     %d candidates, %d measured, %d workers\n",np_,na,workers);
    lp_sort(all, (size_t)na, sizeof(Curve), curve_order);
    int k = 0;
    for (int i = 0; i < na; i++) {
        if (isfinite(all[i].d)) all[k++] = all[i];
        else free(all[i].v);
    }
    if (k) *result = all;
    else free(all);
    for (int c = 0; c < np_; c++) free(cv[c]);
    for (int i = nh0; i < nh; i++) free(h[i].path);
    free(h); free(cv); free(cn); free(pa); free(xyz); free(has); free(pick);
    lp_idmap_free(seen); lp_idmap_free(verts);
    return k;
}

static void head_note(State *st, Cell *x, const lp_id *rel, double conf, int occ){
    cell_note_head(x,rel);
    if (!st->heads) st->heads = lp_idmap_sized(sizeof(HeadStat));
    bool f; HeadStat *s = lp_idmap_at(st->heads, lp_idmap_put(st->heads, rel, &f));
    if (f) memset(s, 0, sizeof *s);
    s->strands++; s->force += conf;
    if (occ >= 0) bit_set(st->pool, &s->support, occ);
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
        if (hub[2 * k + 1]) { st->ctx_hub[i] = 1; continue; }
        st->ctx[i] = km[k]; st->ctx_n[i] = kn[k];
    }
    free(km); free(kn); lp_vec_free(&ids); (void)keys;
}

void couple_ingest_holds(State *st, Field *fd, const Hold *h, int nh, const int *hub, const lp_id *keys, const int *of, int nk, const int *occ_of, int kind){
    const Firmware *fw = st->fw;
    const lp_highway *hw = lp_highway_map(NULL);
    Ids rn = { 0 };
    if (kind == R_CLAIM && occ_of && nk > 0) {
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
        /* Index every allowed, directed form claim before visiting observations.
         * A later winning navigation route cannot erase an alternate reading. */
        if (kind == R_CLAIM && occ_of)
            lp_program_note_form(st,&h[i],rn.v,rn.n);
        uint8_t sr_key[20];
        memcpy(sr_key, &s, 4);
        memcpy(sr_key + 4, rel.b, 16);
        bool fresh = false;
        int *cnt = lp_strmap_get(rel_deg, sr_key, 20, &fresh);
        if (fresh) *cnt = 0;
        (*cnt)++;
    }

    typedef struct { lp_id target, subject; } SenseOrder;
    lp_idmap *senses = lp_idmap_sized(sizeof(SenseOrder));

    for (int i = 0; i < nh; i++) {
        int s = h[i].src; if (s < 0 || s >= nk) continue;
        int o = of[s];
        int raw_occ = occ_of ? occ_of[o] : -1;
        int is_case_var = (raw_occ <= -case_slot_base(st));
        int occ = raw_occ >= 0 ? raw_occ : (is_case_var ? -(raw_occ + case_slot_base(st)) : -1);
        if (occ >= st->nocc) occ = -1;
        int eff_kind = (raw_occ == -2) ? R_DISCOURSE : kind;
        Bits span_sup = { 0 };
        if (occ < 0 && raw_occ != -2) {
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
            lp_note_onward(x,edge_lat,lp_property_endpoint(fw,hw,keys+s,&rel,rn.n,other,tuple_ids(rn.v,rn.n)));
            if (!is_sense_edge || (h[i].matches>0 && h[i].r.rating>LP_GLICKO_RATING))
                note_tuple_evidence(st, x, h[i].entity, keys[s], rel, edge_lat, has_pred_occ, conf, rn.v, rn.n);
            if (is_new || first_claim) x->lateral_hop = edge_lat;
            else if (!edge_lat) x->lateral_hop = 0;
            int recouple_direct = 0;
            if (raw_occ == -2) {
                for (size_t p = 0; p < rn.n; p++) {
                    if (lp_id_eq(&rn.v[p], &keys[s])) continue;
                    for (int j = 0; j < st->nocc; j++) {
                        if (bit_test(&st->open, j) && lp_id_eq(&rn.v[p], &st->occ[j])) {
                            bit_set(st->pool, &span_sup, j);
                            recouple_direct = 1;
                        }
                    }
                    const Cell *pc = cell_find(fd, &rn.v[p]);
                    if (pc) {
                        for (int w=0; w<position_words(st); w++) {
                            uint64_t m = bit_word(&pc->support, w) & bit_word(&st->open, w);
                            if (m) { bit_write(st->pool, &span_sup, w, bit_word(&span_sup, w) | (m)); recouple_direct = 1; }
                        }
                    }
                }
                /* A recoupled edge with no prompt intersection is still
                 * navigable. Salience cannot supply the missing occurrence. */
            }
            if (occ >= 0) {
                int neg = (occ < st->nocc && st->polarity[occ] < 0) ^ flip_occ;
                if (neg) bit_set(st->pool, &x->neg_support, occ);
                else { bit_set(st->pool, &x->support, occ); if (!edge_lat) bit_set(st->pool, &x->direct_support, occ); }
            } else if (bit_count_and(&span_sup, &span_sup) > 0) {
                Bits *dst = flip_occ ? &x->neg_support : &x->support;
                bit_union(st->pool, dst, &span_sup);
                if (!flip_occ && !edge_lat && (raw_occ != -2 || recouple_direct)) {
                    bit_union(st->pool, &x->direct_support, &span_sup);
                }
            }
            if (has_pred_occ) {
                if (flip_occ) {
                    bit_union(st->pool, &x->support, &pred_nsup);
                    bit_union(st->pool, &x->direct_support, &pred_nsup);
                    bit_union(st->pool, &x->neg_support, &pred_sup);
                } else {
                    bit_union(st->pool, &x->support, &pred_sup);
                    bit_union(st->pool, &x->direct_support, &pred_sup);
                    bit_union(st->pool, &x->neg_support, &pred_nsup);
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
                    if (neg) bit_set(st->pool, &xa->neg_support, occ);
                    else { bit_set(st->pool, &xa->support, occ); if (!edge_lat) bit_set(st->pool, &xa->direct_support, occ); }
                } else if (bit_count_and(&span_sup, &span_sup) > 0) {
                    Bits *dst = flip_occ ? &xa->neg_support : &xa->support;
                    bit_union(st->pool, dst, &span_sup);
                    if (!flip_occ && !edge_lat) {
                        bit_union(st->pool, &xa->direct_support, &span_sup);
                    }
                }
                if (has_pred_occ) {
                    bit_union(st->pool, &xa->support, &pred_sup);
                    if (!edge_lat) bit_union(st->pool, &xa->direct_support, &pred_sup);
                    bit_union(st->pool, &xa->neg_support, &pred_nsup);
                }
                lp_note_onward(xa,edge_lat,lp_property_edge(fw,hw,rn.v,&rel,rn.n,(int)p,tuple_ids(rn.v,rn.n)));
                if (!is_sense_edge || (h[i].matches>0 && h[i].r.rating>LP_GLICKO_RATING))
                    note_tuple_evidence(st, xa, h[i].entity, keys[s], rel, edge_lat, has_pred_occ, conf, rn.v, rn.n);
                if (!xa->has_r || conf > lp_confidence(&xa->r, fw->k)) {
                    xa->r = h[i].r; xa->has_r = 1; xa->via = keys[s]; xa->rel = rel; xa->claim_id = h[i].entity;
                }
                if (raw_c > xa->chain_conf) xa->chain_conf = raw_c;
            }
        } else {
            Bits obs_sup = { 0 }, obs_nsup = { 0 };
            if (occ >= 0) {
                if (occ < st->nocc && st->polarity[occ] < 0) bit_set(st->pool, &obs_nsup, occ);
                else bit_set(st->pool, &obs_sup, occ);
            } else if (bit_count_and(&span_sup, &span_sup) > 0) {
                obs_sup = span_sup;
            }
            PathSupport scan={.st=st};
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
            if (hub[2 * k] && lp_tier0_codepoint(T0, &keys[k]) < 0) { hk[nhk] = keys[k]; hof[nhk++] = of[k]; }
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
                    if (fw->order_witness && kind == R_CLAIM) {
                        SenseOrder *order = lp_idmap_get(senses, &h2[i].entity, NULL);
                        *order = (SenseOrder){ rn.v[other], rn.v[0] };
                    }
                } else if (is_sense_edge && other == 0) {
                    x->bridge = 0;
                }
                x->force = lp_cond_parallel(x->force, step_g); x->routes[eff_kind]++;
                int edge_lat = (rn.n == 2) || is_lateral_hop_rel(st, &rel);
                lp_note_onward(x,edge_lat,lp_property_endpoint(fw,hw,hk+s,&rel,rn.n,other,tuple_ids(rn.v,rn.n)));
                if (!is_sense_edge || (h2[i].matches>0 && rt.rating>LP_GLICKO_RATING))
                    note_tuple_evidence(st, x, h2[i].entity, hk[s], rel, edge_lat, 0, conf, rn.v, rn.n);
                if (occ >= 0) {
                    int neg = (occ < st->nocc && st->polarity[occ] < 0) ^ is_neg_rel(st, &rel);
                    if (neg) bit_set(st->pool, &x->neg_support, occ);
                    else { bit_set(st->pool, &x->support, occ); if (!edge_lat) bit_set(st->pool, &x->direct_support, occ); }
                } else if (s >= hubs) {
                    for (int j = 0; j < st->nocc; j++) {
                        if (!bit_test(&span_sup, j)) continue;
                        if ((st->polarity[j] < 0) ^ is_neg_rel(st,&rel)) bit_set(st->pool, &x->neg_support,j);
                        else bit_set(st->pool, &x->support,j);
                    }
                } else if (bit_count_and(&span_sup, &span_sup) > 0) {
                    bit_union(st->pool, &x->support, &span_sup);
                    if (!edge_lat) bit_union(st->pool, &x->direct_support, &span_sup);
                }
                if (pull > 0.0) head_note(st, x, &rel, step_g, occ);
                if (!x->has_r || conf > lp_confidence(&x->r, fw->k)) { x->r = rt; x->has_r = 1; x->via = hk[s]; x->rel = rel; x->claim_id = h2[i].entity; }
                if (raw_c > x->chain_conf) x->chain_conf = raw_c;
            }
            holds_free(h2, n2);
        }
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
static void couple_scope_args(Args *args, const State *st){
    if (st->witness_scoped) arg_ids(args,st->witness_scope,(size_t)st->nwitness_scope);
    else arg_null(args);
    arg_f64_bin(args,st->fw->k);
    arg_id(args,&st->prompt);
}

int couple(State *st, Field *fd, const lp_id *ids, int n, const int *occ_of, int kind, Curve *near, int keep){
    if (!n) return 0;
    const Firmware *fw = st->fw;
    if (!os_config()->couple_sql) {
        lp_id *keys = malloc(sizeof(lp_id) * (size_t)n);
        int *of = malloc(sizeof(int) * (size_t)n), nk = 0;
        for (int o = 0; o < n; o++) {
            if (occ_of && occ_of[o] >= 0 && occ_of[o] < st->nocc && !st->composed[occ_of[o]]) continue;
            keys[nk] = ids[o]; of[nk++] = o;
        }
        if (nk && !require_probes(st,1)) { free(of); free(keys); return 0; }
        int *hub = malloc(sizeof(int) * 2 * (size_t)(nk ? nk : 1));
        ForwardHolders batch=forward_holders(st->pg,keys,nk,fw->fan,
            st->witness_scope,st->nwitness_scope,st->witness_scoped,hub);
        Hold *h=batch.rows;
        int nh=batch.n;
        if (batch.owner) { st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)PQntuples(batch.owner); }
        couple_ingest_holds(st, fd, h, nh, hub, keys, of, nk, occ_of, kind);
        Curve *ranked = NULL;
        int nn = keep > 0 ? shape_measured(st, ids, n, occ_of, h, nh, &ranked) : 0;
        if (nn > 0) {
            for (int i = 0; i < nn; i++) {
                if (i < keep) near[i] = ranked[i];
                else free(ranked[i].v);
            }
            free(ranked);
            if (nn > keep) nn = keep;
        }
        forward_holders_free(&batch); free(hub); free(keys); free(of);
        return nn;
    }
    if (st->witness_scoped && st->nwitness_scope <= 0) return 0;
    if (!require_probes(st,1)) return 0;
    Args a = { 0 };
    arg_ids(&a, ids, (size_t)n); arg_i64(&a, (int64_t)fw->fan); arg_refused(&a);
    arg_i16(&a, (int16_t)(keep > 0 ? fw->shape : -1)); arg_f64_bin(&a, fw->shape_n);
    arg_i32(&a,keep);
    couple_scope_args(&a,st);
    PGresult *q = call_st(st, LP_SQL_COUPLE, &a);
    int nn=0;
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
            if (occ >= 0) bit_set(st->pool, &x->support, occ);
            continue;
        }
        lp_rating rt = col_rating(q, r, 3); lp_id part[3] = { *col_id(q, r, 6), *col_id(q, r, 7), *id };
        double conf = lp_cond_series(lp_confidence(&rt, fw->k), strand_weight(fw, fw->id.weigh, part, 3));
        x->force = lp_cond_parallel(x->force, lp_cond_series(conf, pull));
        x->routes[kind]++; if (occ >= 0) bit_set(st->pool, &x->support, occ);
        if (!x->has_r || conf > lp_confidence(&x->r, fw->k)) {
            lp_id cid = {{0}};
            if (lp_id_eq(&part[0], &part[1])) { lp_id p2[2] = { part[0], part[2] }; lp_id_compose(p2, 2, &cid); }
            else lp_id_compose(part, 3, &cid);
            x->r = rt; x->has_r = 1; x->via = part[0]; x->rel = part[1]; x->claim_id = cid;
        }
    }
    PQclear(q); args_free(&a); free(ord);
    return nn;
}

static int next_order(const void *left,const void *right){
    const Next *a=left,*b=right;
    if (a->len!=b->len) return a->len>b->len ? -1 : 1;
    if (a->times!=b->times) return a->times>b->times ? -1 : 1;
    return memcmp(a->id.b,b->id.b,sizeof a->id.b);
}

/* The intersection is a necessary condition only. Read observations in
 * one scope, then verify ordered, overlapping runs on their packed paths.
 * For each successor only the longest matching suffix votes. */
int lp_program_suffix_counts(lp_idmap *counts,lp_path path,int tier,
                             const lp_id *ids,const uint8_t *tiers,int n,int first,Ids *scratch){
    int hits=0;
    for (int i=first;i>=0;i--) {
        if (tier<=tiers[i]) break;
        int len=n-i;
        size_t found=lp_path_follows(path,ids+i,(size_t)len,scratch->v,scratch->cap);
        if (!found) break;
        if (found>scratch->cap) {
            lp_vec_reserve(scratch,found);
            lp_path_follows(path,ids+i,(size_t)len,scratch->v,scratch->cap);
        }
        for (size_t j=0;j<found;j++) {
            bool fresh;
            Next *x=lp_idmap_get(counts,scratch->v+j,&fresh);
            if (fresh || x->len<len) *x=(Next){.id=scratch->v[j],.len=len};
            if (x->len==len) x->times++;
        }
        hits++;
    }
    return hits;
}

static int joint_follows(State *st,Next **result,int first){
    int n=st->ntraj;
    const lp_id *ids=st->traj.v;
    Args a={0};
    arg_ids(&a,ids+first,1);
    arg_ids(&a,ids+first+1,(size_t)(n-first-1));
    if (st->witness_scoped) arg_ids(&a,st->witness_scope,(size_t)st->nwitness_scope);
    PGresult *q=call_st(st,st->witness_scoped ? LP_SQL_SUFFIX_PATHS_SCOPED : LP_SQL_SUFFIX_PATHS,&a);
    lp_idmap *counts=lp_idmap_sized(sizeof(Next));
    Ids scratch={0};
    int floor=-1;
    for (int i=first;i<n;i++) if (st->occ_tier[i]>floor) floor=st->occ_tier[i];
    for (int r=0;r<PQntuples(q);r++) {
        int tier=col_i16(q,r,1);
        if (tier<=floor) continue;
        lp_path path=lp_path_of((const uint8_t *)PQgetvalue(q,r,0),(size_t)PQgetlength(q,r,0));
        lp_program_suffix_counts(counts,path,tier,ids,st->occ_tier,n,first,&scratch);
    }
    size_t m=lp_idmap_count(counts);
    Next *out=m ? lp_alloc(sizeof *out*m) : NULL;
    for (size_t i=0;i<m;i++) out[i]=*(Next *)lp_idmap_at(counts,i);
    if (m>1) lp_sort(out,m,sizeof *out,next_order);
    if (st->trace_out)
        fprintf(st->trace_out,"FOLLOWS    %d required positions, %d intersecting paths, %zu successors\n",
                n-first,PQntuples(q),m);
    lp_vec_free(&scratch); lp_idmap_free(counts); PQclear(q); args_free(&a);
    *result=out;
    return (int)m;
}

int follows(State *st, Next **result, int first){
    *result = NULL;
    if (st->witness_scoped && st->nwitness_scope <= 0) return 0;
    int n = st->ntraj;
    if (n <= 0 || !require_probes(st,1)) return 0;
    if (first>=0 && first<n-1 && n==st->nocc) return joint_follows(st,result,first);
    Args a = { 0 };
    arg_ids(&a, st->traj.v, (size_t)n);
    arg_i64(&a, (int64_t)st->fw->fan);
    if (st->witness_scoped) arg_ids(&a, st->witness_scope, (size_t)st->nwitness_scope);
    PGresult *q = call_st(st, st->witness_scoped ? LP_SQL_FORWARD_SUFFIX_SCOPED : LP_SQL_FORWARD_SUFFIX, &a);
    /* Ordered longest suffix first. Keep the most specific count for
     * each distinct successor without double counting shorter suffixes. */
    Next *out = PQntuples(q) ? lp_alloc(sizeof *out * (size_t)PQntuples(q)) : NULL;
    *result = out;
    int m = 0; lp_idmap *seen = lp_idmap_new();
    for (int r = 0; r < PQntuples(q); r++) {
        int len = col_i32(q, r, 1) - col_i32(q, r, 0) + 1;
        bool fresh; lp_idmap_put(seen, col_id(q, r, 2), &fresh); if (!fresh) continue;
        out[m].id = *col_id(q, r, 2); out[m].times = col_i64(q, r, 3); out[m].len = len; m++;
    }
    lp_idmap_free(seen); PQclear(q); args_free(&a);
    return m;
}

/* Before the first election a distance is looked up only by proposal
 * identity. Resolve exactly those trajectories. Centroid rank cannot
 * prove anything about Frechet, DTW or EDR order. */
void lp_program_shape_proposals(State *st,Prop *pp,int np){
    if (np<2 || st->nocc<2 || envelope_hit(st)) return;
    int compare=0;
    for (int k=0;k<st->fw->nelect;k++) compare|=st->fw->elect[k]==FW_E_SHAPE;
    if (!compare) return;
    lp_idmap *keys=lp_idmap_new();
    for (int i=0;i<np;i++)
        if (lp_tier0_codepoint(T0,&pp[i].id)<0) lp_idmap_put(keys,&pp[i].id,NULL);
    size_t count=lp_idmap_count(keys);
    lp_idmap *scores=lp_idmap_sized(sizeof(double));
    for (size_t at=0;at<count && !envelope_hit(st);) {
        size_t n=count-at;
        if (n>DB_ID_WINDOW) n=DB_ID_WINDOW;
        if (!require_probes(st,1)) break;
        int nh=0;
        Hold *paths=paths_of(st->pg,lp_idmap_keys(keys)+at,(int)n,&nh);
        st->trips++; st->work.db_probes++; st->work.rows_scanned+=(uint64_t)nh;
        Curve *curves=NULL;
        int measured=shape_measured(st,st->occ,st->nocc,NULL,paths,nh,&curves);
        for (int j=0;j<measured;j++) {
            bool fresh;
            double *value=lp_idmap_get(scores,&curves[j].id,&fresh);
            if (fresh || curves[j].d<*value) *value=curves[j].d;
            free(curves[j].v);
        }
        free(curves); holds_free(paths,nh);
        at+=n;
    }
    for (int i=0;i<np;i++) {
        const double *d=lp_idmap_lookup(scores,&pp[i].id);
        if (d) pp[i].shape=*d;
    }
    lp_idmap_free(scores); lp_idmap_free(keys);
}

/* A later form proposal requires the next composition after the LAST
 * matching pass operand. Read the union of their trajectory postings once.
 * A nonmatching path, or a path ending at that match, cannot contribute.
 * Test packed vertices before coordinate resolution or run expansion. */
static int shape_successors(State *st,const lp_id *ids,int n,Curve **result){
    if (!require_probes(st,1)) return 0;
    lp_idmap *window=lp_idmap_new();
    for (int i=0;i<n;i++) lp_idmap_put(window,ids+i,NULL);
    int nh=0;
    Hold *rows=holds_trajectory_union(st->pg,lp_idmap_keys(window),(int)lp_idmap_count(window),
        st->witness_scope,st->nwitness_scope,st->witness_scoped,&nh);
    st->trips++; st->work.db_probes++; st->work.rows_scanned+=(uint64_t)nh;
    int kept=0;
    for (int i=0;i<nh;i++){
        lp_path p=lp_path_of(rows[i].path,(size_t)rows[i].path_len);
        int successor=0,match=0;
        for (size_t j=p.n;j>0;j--){
            lp_id id=lp_path_id(p,j-1);
            if (lp_idmap_find(window,&id)>=0) { match=1; break; }
            if (lp_tier0_codepoint(T0,&id)<0) successor=1;
        }
        if (match && successor) rows[kept++]=rows[i];
        else free(rows[i].path);
    }
    lp_idmap_free(window);
    int count=shape_measured(st,ids,n,NULL,rows,kept,result);
    holds_free(rows,kept);
    return count;
}

int shape_near(State *st, const lp_id *ids, int n, const int *occ_of, const Hold *initial, int nh_initial, Curve **result){
    *result = NULL;
    if (n < 2 || !st->fw->nearest || (st->witness_scoped && !st->nwitness_scope)) return 0;
    if (st->fw->nearest<0) return shape_successors(st,ids,n,result);
    if (occ_of && !os_config()->couple_sql)
        return shape_measured(st, ids, n, occ_of, initial, nh_initial, result);
    const Firmware *fw = st->fw;
    if (!os_config()->couple_sql) {
        lp_id *keys = malloc(sizeof(lp_id) * (size_t)n); int nk = 0;
        for (int i = 0; i < n; i++) if (lp_tier0_codepoint(T0, &ids[i]) < 0) keys[nk++] = ids[i];
        if (nk && !require_probes(st,1)) { free(keys); return 0; }
        int *hub = malloc(sizeof(int) * 2 * (size_t)(nk ? nk : 1)), nh = 0;
        Hold *h = nk ? holds_capped_scoped(st->pg, keys, nk, fw->fan, 0, 2,
            st->witness_scope, st->nwitness_scope, st->witness_scoped, hub, &nh) : NULL;
        if (nk) { st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nh; }
        int k = shape_measured(st, ids, n, NULL, h, nh, result);
        holds_free(h, nh); free(hub); free(keys);
        return k;
    }
    if (st->witness_scoped && st->nwitness_scope <= 0) return 0;
    if (!require_probes(st,1)) return 0;
    Args a = { 0 }; arg_ids(&a, ids, (size_t)n); arg_i64(&a, (int64_t)fw->fan); arg_refused(&a);
    arg_i16(&a, (int16_t)fw->shape); arg_f64_bin(&a, fw->shape_n); arg_i32(&a, fw->nearest);
    couple_scope_args(&a,st);
    PGresult *q = call_st(st, LP_SQL_COUPLE_SCAN, &a);
    int m = PQntuples(q), nn = 0;
    Curve *all = malloc(sizeof(Curve) * (size_t)(m ? m : 1));
    for (int r = 0; r < m; r++) {
        const lp_id *id = col_id(q, r, 0); if (lp_id_eq(id, &st->prompt)) continue;
        Curve *c = &all[nn++]; c->id = *id; c->d = col_f64(q, r, 9);
        const uint8_t *v = (const uint8_t *)PQgetvalue(q, r, 10); size_t vl = (size_t)PQgetlength(q, r, 10), na = lp_pg_ids_read(v, vl, NULL, 0);
        c->v = malloc(sizeof(lp_id) * (na ? na : 1)); c->nv = (int)lp_pg_ids_read(v, vl, c->v, na);
    }
    lp_sort(all, (size_t)nn, sizeof(Curve), curve_order);
    *result = all;
    PQclear(q); args_free(&a);
    return nn;
}

void context(State *st, int from, int to){
    if (to<=from) return;
    int *at=lp_alloc((size_t)(to-from)*sizeof *at);
    lp_idmap *ready=lp_idmap_sized(sizeof(int)), *pending=lp_idmap_new();
    for (int i=0;i<to;i++) if (st->ctx[i] || st->ctx_hub[i]) {
        bool fresh;
        int *source=lp_idmap_get(ready,&st->occ[i],&fresh);
        if (fresh) *source=i;
    }
    for (int i=from;i<to;i++) {
        at[i-from]=-1;
        if (st->ctx[i] || st->ctx_hub[i] || !st->composed[i] || st->role[i]<=0.0) continue;
        const int *source=lp_idmap_lookup(ready,&st->occ[i]);
        if (source) {
            st->ctx[i]=st->ctx[*source]; st->ctx_n[i]=st->ctx_n[*source]; st->ctx_hub[i]=st->ctx_hub[*source];
        } else at[i-from]=(int)lp_idmap_put(pending,&st->occ[i],NULL);
    }
    lp_idmap_free(ready);
    int nk=(int)lp_idmap_count(pending);
    if (nk && require_probes(st,1)) {
        const lp_id *keys=lp_idmap_keys(pending);
        int *hub=lp_alloc(2*(size_t)nk*sizeof *hub), nh=0;
        Hold *h=holds_capped_scoped(st->pg,keys,nk,st->fw->fan,0,2,
            st->witness_scope,st->nwitness_scope,st->witness_scoped,hub,&nh);
        st->trips++; st->work.db_probes++; st->work.rows_scanned+=(uint64_t)nh;
        lp_program_context_fill(st,from,to,at,nk,h,nh,hub,keys);
        holds_free(h,nh); lp_free(hub);
    }
    lp_idmap_free(pending); lp_free(at);
}

int beside_grounds(const State *st, int i, const lp_id *id){
    int c = beside(st, i, id); if (c < 2 || !st->ctx_n[i] || !st->ctx_total) return 0;
    int64_t k = lp_idmap_find(st->ctx_all, id);
    double base = k < 0 ? 0.0 : (double)*lp_idmap_value(st->ctx_all, (size_t)k) / st->ctx_total;
    return base > 0.0 && ((double)c / st->ctx_n[i]) >= st->fw->lift * base;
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
        if (lp_id_eq(&path->entity,&st->prompt) ||
            lp_is_internal_metadata_path(st->c,path->path,(size_t)path->path_len)) continue;
        if (path->claim && !path->stood) continue;
        path_into(&prn,lp_path_of(path->path,(size_t)path->path_len));
        int piv_occ=anchors[slice->pivot].ordinal;
        int predicate=0;
        double sc=0;
        if (path->claim) {
            if (prn.n < 3 || !head_read(fw, prn.v, prn.n)) continue;
            predicate = lp_match_prompt_predicate_occ(st, prn.v, prn.n, NULL, NULL, NULL);
            if (!predicate && is_lateral_hop_rel(st, &prn.v[1])) continue;
            sc = lp_cond_series(lp_confidence(&path->r, fw->k), strand_weight(fw, fw->id.weigh, prn.v, (int)prn.n));
        }
        for (size_t j=slice->start;j<slice->end;j++,vote_seq++) {
            int p_occ=anchors[joint.ranks.v[j]].ordinal;
            if (path->claim) {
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
            double dens = lp_clamp01(2.0 / (double)(plen >= 2 ? plen : 2));
            double pair_pull = lp_cond_parallel(st->role[piv_occ], st->role[p_occ]);
            x->force = lp_cond_parallel(x->force, lp_cond_series(dens, pair_pull));
            x->routes[R_CONTAIN]++;
            bit_set(st->pool, &x->support, piv_occ); bit_set(st->pool, &x->support, p_occ);
            bit_set(st->pool, &x->direct_support, piv_occ); bit_set(st->pool, &x->direct_support, p_occ);
            if (plen >= 3 && lp_idmap_find(voted_paths,&path->entity)<0) {
                int p0 = -1, p1 = -1;
                for (size_t k = 0; k < plen && (p0<0 || p1<0); k++) {
                    if (p0 < 0 && lp_id_eq(&prn.v[k], &st->occ[piv_occ])) p0 = (int)k;
                    if (p1 < 0 && lp_id_eq(&prn.v[k], &st->occ[p_occ])) p1 = (int)k;
                }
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
                            tv->attn += dens / (1.0 + (double)gap);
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
            if (!require_probes(st,1)) {
                lp_free(vids); lp_free(vmask); lp_free(topv);
                lp_idmap_free(voted_paths); lp_idmap_free(vmap); lp_vec_free(&prn);
                return;
            }
            LpPostingStats *vsal=lp_alloc((size_t)ntopv*sizeof *vsal);
            double posting_start=now();
            posting_stats_of(st->pg,vids,ntopv,role_bk && !st->witness_scoped ? vmask : NULL,NULL,vsal);
            st->trips++; st->work.db_probes++;
            st->work.rows_scanned+=(uint64_t)ntopv;
            if (lp_program_cli_times && st->trace_out)
                fprintf(st->trace_out,"[TIME] joint candidate statistics=%0.1fms keys=%d\n",
                        (now()-posting_start)*1000.0,ntopv);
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
                double ib=vsal[vi].info_bits;
                int64_t vdf=vsal[vi].df;
                /* Role and information already enter the product below. A
                 * positive contribution survives regardless of other roles
                 * or the number of observations read in a block. */
                if (role_w > 0.0 && ib > 0.0 && vdf > 0) {
                    double attn_c = topv[vi].attn / (1.0 + topv[vi].attn);
                    double ib_c = st->max_info_bits > ib ? lp_clamp01(ib / st->max_info_bits) : 1.0;
                    topv[vi].score = lp_cond_series(attn_c, lp_cond_series(ib_c, role_w));
                }
            }
            lp_free(vsal);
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
