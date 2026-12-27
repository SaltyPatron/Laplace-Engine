/* Forward 4D trajectory shape measurement and nearest-curve nomination. */
#include "program_internal.h"
#include "laplace/geometry.h"
#include <omp.h>

static PGresult *shape_nearest(State *st, Args *a, int16_t lower, int16_t upper){
    LpFormFilter form=program_form(st->fw);
    if (!form.min_tier && !form.max_tier && !form.required && !form.forbidden)
        return call_st(st,upper==1 ? LP_SQL_SHAPE_NEAREST_WORDS : LP_SQL_SHAPE_NEAREST_ENTITIES,a);
    if (!form.min_tier && !form.max_tier) {
        form.min_tier=lower;
        form.max_tier=upper;
    }
    arg_form_bounds(a,form,true);
    return call_st(st,LP_SQL_SHAPE_NEAREST_MASKED,a);
}

static int curve_order(const void *a, const void *b){
    const Curve *x = a, *y = b;
    return x->d < y->d ? -1 : x->d > y->d ? 1 : memcmp(&x->id, &y->id, 16);
}
static double shape_measure(int shape, double shape_n, const double *a, size_t na, const double *b, size_t nb){
    switch (shape) {
    case FW_FRECHET_SUB: return lp_frechet4_sub(a, na, b, nb, NULL, NULL);
    case FW_HAUSDORFF: return lp_hausdorff4(a, na, b, nb);
    case FW_OUTLIERS: return lp_frechet4_outliers(a, na, b, nb, (unsigned)shape_n);
    case FW_DTW: { size_t s; double d = lp_dtw4(a, na, b, nb, &s); return s ? d / (double)s : d; }
    case FW_EDR: return (double)lp_edr4(a, na, b, nb, shape_n);
    default: return lp_frechet4(a, na, b, nb);
    }
}

/* Intrinsic S^3 geodesic centroid (lp_slerp4 for 2 points, lp_karcher_mean4 for >= 3)
 * scaled by weighted radial depth in B^4 so compositional altitude is preserved. */
static int shape_karcher_centroid4(const double *pc, const uint8_t *hc, const double *weights, int n, double out[4]){
    double *unit = lp_alloc((size_t)(n ? n : 1) * 4 * sizeof *unit);
    double *uw = lp_alloc((size_t)(n ? n : 1) * sizeof *uw);
    double r_sum = 0.0, w_sum = 0.0, raw_r = 0.0;
    double euc[4] = {0}, raw_euc[4] = {0};
    int nu = 0, raw_m = 0;
    for (int k = 0; k < n; k++) {
        if (!hc[k]) continue;
        const double *p = pc + 4 * k;
        double norm2 = ((p[0] * p[0] + p[1] * p[1]) + p[2] * p[2]) + p[3] * p[3];
        double r = sqrt(norm2);
        raw_m++;
        raw_r += r;
        for (int d = 0; d < 4; d++) raw_euc[d] += p[d];
        double w = weights ? weights[k] : 1.0;
        if (w > 0.0) {
            for (int d = 0; d < 4; d++) euc[d] += w * p[d];
            r_sum += w * r;
            w_sum += w;
            if (r > 1e-12) {
                for (int d = 0; d < 4; d++) unit[4 * nu + d] = p[d] / r;
                uw[nu++] = w;
            }
        }
    }
    if (raw_m <= 0) { lp_free(unit); lp_free(uw); return 0; }
    if (nu == 0) {
        /* Fallback when all weights were zero: use all valid points uniformly. */
        for (int k = 0; k < n; k++) {
            if (!hc[k]) continue;
            const double *p = pc + 4 * k;
            double r = sqrt(((p[0] * p[0] + p[1] * p[1]) + p[2] * p[2]) + p[3] * p[3]);
            if (r > 1e-12) {
                for (int d = 0; d < 4; d++) unit[4 * nu + d] = p[d] / r;
                uw[nu++] = 1.0;
            }
        }
        w_sum = (double)raw_m;
        r_sum = raw_r;
        memcpy(euc, raw_euc, sizeof euc);
    }
    double mean_r = w_sum > 0.0 ? (r_sum / w_sum) : (raw_r / (double)raw_m);
    if (mean_r > 1.0) mean_r = 1.0;
    double dir[4] = {0};
    int ok = 0;
    if (nu == 1) {
        memcpy(dir, unit, sizeof dir);
        ok = 1;
    } else if (nu == 2) {
        double t = (uw[0] + uw[1] > 0.0) ? (uw[1] / (uw[0] + uw[1])) : 0.5;
        lp_slerp4(unit, unit + 4, t, dir);
        double dn = sqrt(((dir[0] * dir[0] + dir[1] * dir[1]) + dir[2] * dir[2]) + dir[3] * dir[3]);
        ok = (dn > 1e-12 && isfinite(dn));
    } else if (nu >= 3) {
        if (lp_karcher_mean4(unit, (size_t)nu, dir)) {
            double dn = sqrt(((dir[0] * dir[0] + dir[1] * dir[1]) + dir[2] * dir[2]) + dir[3] * dir[3]);
            ok = (dn > 1e-12 && isfinite(dn));
        }
    }
    if (ok) {
        for (int d = 0; d < 4; d++) out[d] = dir[d] * mean_r;
    } else if (w_sum > 0.0) {
        for (int d = 0; d < 4; d++) out[d] = euc[d] / w_sum;
    } else {
        for (int d = 0; d < 4; d++) out[d] = raw_euc[d] / (double)raw_m;
    }
    lp_free(unit); lp_free(uw);
    return raw_m;
}

static int shape_measured_mode(State *st, const lp_id *ids, int n, const int *occ_of,
                               const Hold *h0, int nh0, int sub_align, Curve **result){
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
        double *ws = calloc((size_t)n, sizeof(double));
        program_coords(st, ids, n, pc, hc);
        for (int k = 0; k < n; k++) {
            if (!hc[k]) continue;
            int occ = occ_of ? occ_of[k] : -1;
            if (occ < 0) occ = lp_prompt_first(st, &ids[k]);
            if (occ >= 0 && occ < st->nocc) {
                if (!st->composed[occ]) ws[k] = 0.0;
                else if (st->nsalience > 0 && st->salience[occ] > 0.0) ws[k] = st->salience[occ];
                else ws[k] = st->role[occ] > 0.0 ? st->role[occ] : fw->lambda;
            } else if (lp_program_content_id(&ids[k])) {
                ws[k] = 1.0;
            }
        }
        double cen[4] = { 0 };
        int m = shape_karcher_centroid4(pc, hc, ws, n, cen);
        if (m >= 2 && require_probes(st, 1)) {
            uint8_t pt[64]; size_t pl = lp_ewkb_point4(cen, pt, sizeof pt);
            Args a = { 0 }; arg_raw(&a, pt, pl); arg_i32(&a, (int32_t)knn_k);
            PGresult *q = shape_nearest(st,&a,3,0);
            int nq = PQntuples(q);
            lp_id *gid = malloc(sizeof(lp_id) * (size_t)(nq ? nq : 1));
            for (int r = 0; r < nq; r++) memcpy(gid[r].b, PQgetvalue(q, r, 0), 16);
            PQclear(q); args_free(&a);
            int ng = 0;
            bool read_paths = nq && require_probes(st, 1);
            Hold *g = read_paths ? paths_of(st->pg, gid, nq, &ng) : NULL;
            if (read_paths) { st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)ng; }
            if (ng > 0) {
                h = realloc(h, sizeof(Hold) * ((size_t)nh + ng));
                memcpy(h + nh, g, sizeof(Hold) * (size_t)ng);
                nh += ng;
            }
            free(g); free(gid);
        }
        free(ws); free(pc); free(hc);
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
    int workers = 0;
    /* Missing coordinates invalidate a trajectory. Closing a gap would
     * compare a different sequence under the original identity. */
    if (npa >= 2 && npa == (size_t)n) {
        int requested = omp_get_max_threads();
        if (requested > np_) requested = np_;
        #pragma omp parallel num_threads(requested) reduction(+:workers)
        {
            double *b = NULL;
            size_t capacity = 0;
            int active = 0;
            #pragma omp for schedule(static)
            for (int c = 0; c < np_; c++) {
                active = 1;
                all[c].v = NULL;
                lp_reserve((void **)&b, &capacity, (size_t)cn[c], 4 * sizeof *b);
                size_t m = 0;
                for (int i = 0; i < cn[c]; i++) {
                    int64_t q = lp_idmap_find(verts, &cv[c][i]);
                    if (q >= 0 && has[q]) { memcpy(b + 4 * m, xyz + 4 * q, 32); m++; }
                }
                if (m < 2 || m != (size_t)cn[c]) continue;
                all[c].id = h[pick[c]].entity;
                int mode = (sub_align && fw->shape == FW_FRECHET && m > npa) ? FW_FRECHET_SUB : fw->shape;
                all[c].d = shape_measure(mode, fw->shape_n, pa, npa, b, m);
                all[c].v = cv[c]; all[c].nv = cn[c]; cv[c] = NULL;
            }
            workers += active;
            lp_free(b);
        }
        for (int c = 0; c < np_; c++) if (all[c].v) all[na++] = all[c];
    }
    if (st->trace_out) fprintf(st->trace_out, "CURVES     %d candidates, %d measured, %d workers%s\n",
                               np_, na, workers, sub_align ? " (sub-trajectory)" : "");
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

int lp_program_shape_measured(State *st, const lp_id *ids, int n, const int *occ_of, const Hold *h0, int nh0, Curve **result){
    return shape_measured_mode(st, ids, n, occ_of, h0, nh0, 0, result);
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
        Hold *paths=paths_into_reader(st->pg,st->rd,lp_idmap_keys(keys)+at,(int)n,&nh);
        st->trips++; st->work.db_probes++; st->work.rows_scanned+=(uint64_t)nh;
        Curve *curves=NULL;
        int measured=lp_program_shape_measured(st,st->occ,st->nocc,NULL,paths,nh,&curves);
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
    int count=lp_program_shape_measured(st,ids,n,NULL,rows,kept,result);
    holds_free(rows,kept);
    return count;
}

int shape_near(State *st, const lp_id *ids, int n, const int *occ_of, const Hold *initial, int nh_initial, Curve **result){
    *result = NULL;
    if (n < 2 || !st->fw->nearest || (st->witness_scoped && !st->nwitness_scope)) return 0;
    if (st->fw->nearest<0) return shape_successors(st,ids,n,result);
    if (occ_of && !os_config()->couple_sql)
        return lp_program_shape_measured(st, ids, n, occ_of, initial, nh_initial, result);
    const Firmware *fw = st->fw;
    if (!os_config()->couple_sql) {
        lp_id *keys = malloc(sizeof(lp_id) * (size_t)n); int nk = 0;
        for (int i = 0; i < n; i++) if (lp_tier0_codepoint(T0, &ids[i]) < 0) keys[nk++] = ids[i];
        if (nk && !require_probes(st,1)) { free(keys); return 0; }
        int *hub = malloc(sizeof(int) * 2 * (size_t)(nk ? nk : 1)), nh = 0;
        ForwardHolders batch=forward_holders(st->pg,keys,nk,fw->fan,
            st->witness_scope,st->nwitness_scope,st->witness_scoped,hub,2,program_form(fw));
        Hold *h=batch.rows;
        nh=batch.n;
        if (nk) { st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nh; }
        int k = lp_program_shape_measured(st, ids, n, NULL, h, nh, result);
        forward_holders_free(&batch); free(hub); free(keys);
        return k;
    }
    if (st->witness_scoped && st->nwitness_scope <= 0) return 0;
    if (!require_probes(st,1)) return 0;
    Args a = { 0 }; arg_ids(&a, ids, (size_t)n); arg_i64(&a, (int64_t)fw->fan); arg_refused(&a);
    arg_i16(&a, (int16_t)fw->shape); arg_f64_bin(&a, fw->shape_n); arg_i32(&a, fw->nearest);
    lp_program_couple_scope_args(&a,st);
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

static int record_form_distances(lp_idmap *distances,Curve *curves,int ncv){
    int changed=0;
    for (int i=0; i<ncv; i++) {
        bool fresh;
        double *d=lp_idmap_get(distances,&curves[i].id,&fresh);
        if (fresh || curves[i].d < *d) {
            *d=curves[i].d;
            changed++;
        }
        free(curves[i].v);
    }
    free(curves);
    return changed;
}

/* Measure only trajectories already admitted by the scoped holder read.
 * A single composite anchor denotes its own ordered child trajectory. */
static int relax_direct(State *st, lp_idmap *distances, const lp_id *anc, int nanc,
                        const Hold *rows, int nr){
    if (!distances || !nr) return 0;
    lp_idmap *anchors=lp_idmap_new();
    for (int i=0; i<nanc; ++i) lp_idmap_put(anchors,anc+i,NULL);
    Hold *eligible=lp_alloc((size_t)nr*sizeof *eligible);
    int ne=0;
    for (int i=0; i<nr; ++i) {
        if (rows[i].claim) continue;
        lp_path path=lp_path_of(rows[i].path,(size_t)rows[i].path_len);
        for (size_t j=0; j<path.n; ++j) {
            lp_id id=lp_path_id(path,j);
            if (lp_idmap_find(anchors,&id)<0) continue;
            eligible[ne++]=rows[i];
            break;
        }
    }
    lp_idmap_free(anchors);
    lp_id *children=NULL;
    if (ne && nanc==1 && require_probes(st,1)) {
        int np=0;
        Hold *parent=paths_of(st->pg,anc,1,&np);
        ++st->trips; ++st->work.db_probes; st->work.rows_scanned+=(uint64_t)np;
        if (np) {
            size_t count=lp_path_ids(parent->path,(size_t)parent->path_len,NULL,0);
            children=lp_alloc(count*sizeof *children);
            nanc=(int)lp_path_ids(parent->path,(size_t)parent->path_len,children,count);
            anc=children;
        }
        holds_free(parent,np);
    }
    Curve *curves=NULL;
    int nc=ne ? shape_measured_mode(st,anc,nanc,NULL,eligible,ne,1,&curves) : 0;
    lp_free(children);
    lp_free(eligible);
    return record_form_distances(distances,curves,nc);
}

int lp_program_shape_relax(State *st, Field *fd, lp_idmap *distances, const Bits *target_occ,
                           const Hold *form_rows, int nform_rows){
    if (!st || !fd || envelope_hit(st) || (st->witness_scoped && !st->nwitness_scope)) return 0;
    const Firmware *fw = st->fw;
    if (!fw->nearest) return 0;
    lp_id *anc = lp_alloc((size_t)(st->nocc ? st->nocc : 1) * sizeof *anc);
    int *occ_of = lp_alloc((size_t)(st->nocc ? st->nocc : 1) * sizeof *occ_of);
    int nanc = 0;
    int use_slice = (target_occ && bit_any(target_occ));
    for (int pass = 0; pass < 2 && nanc == 0; pass++) {
        int sliced = (pass == 0 && use_slice);
        for (int i = 0; i < st->nocc; i++) {
            if (!st->composed[i] || !bit_test(&st->open, i) || st->polarity[i] < 0 || !(st->role[i] > 0.0)) continue;
            if (sliced && !bit_test(target_occ, i)) continue;
            anc[nanc] = st->occ[i];
            occ_of[nanc] = i;
            nanc++;
        }
        if (!sliced) break;
    }
    if (nanc <= 0) { lp_free(anc); lp_free(occ_of); return 0; }
    if (fw->nearest<0) {
        int changed=relax_direct(st,distances,anc,nanc,form_rows,nform_rows);
        lp_free(anc); lp_free(occ_of);
        return changed;
    }

    double *pc = lp_alloc((size_t)nanc * 4 * sizeof *pc);
    uint8_t *hc = lp_alloc((size_t)nanc);
    double *ws = lp_zalloc((size_t)nanc * sizeof *ws);
    program_coords(st, anc, nanc, pc, hc);
    for (int k = 0; k < nanc; k++) {
        if (!hc[k]) continue;
        int occ = occ_of[k];
        ws[k] = (st->nsalience > 0 && st->salience[occ] > 0.0) ? st->salience[occ] : st->role[occ];
    }
    double cen[4] = {0};
    int m = shape_karcher_centroid4(pc, hc, ws, nanc, cen);
    lp_free(ws); lp_free(pc); lp_free(hc);
    if (m <= 0 || !require_probes(st, 1)) { lp_free(anc); lp_free(occ_of); return 0; }

    const int knn_k = fw->nearest;
    uint8_t pt[64];
    size_t pl = lp_ewkb_point4(cen, pt, sizeof pt);

    lp_idmap *cand_map = lp_idmap_new();
    LpFormFilter form=program_form(fw);
    if (nanc == 1) {
        /* 1. Fast index-only B-tree Hilbert neighborhood on tier-1 word forms. */
        Args ha = {0};
        arg_raw(&ha, pt, pl);
        arg_raw(&ha, anc[0].b, sizeof(lp_id));
        arg_i32(&ha, knn_k);
        arg_i16(&ha, form.min_tier>0 ? (int16_t)form.min_tier : 1);
        arg_form_mask(&ha,form.required);
        arg_form_mask(&ha,form.forbidden);
        PGresult *hq = call_st(st, LP_SQL_SHAPE_HILBERT_NEIGHBORS, &ha);
        int nhq = PQntuples(hq);
        for (int r = 0; r < nhq; r++) {
            lp_id id; memcpy(id.b, PQgetvalue(hq, r, 0), 16);
            if (!lp_id_eq(&id, &st->prompt) && !lp_id_eq(&id, &anc[0]) && lp_tier0_codepoint(T0, &id) < 0)
                lp_idmap_put(cand_map, &id, NULL);
        }
        PQclear(hq); args_free(&ha);

        /* 2. Exact 4D kNN (masked when firmware declares mask constraints). */
        if (require_probes(st, 1)) {
            Args a = {0};
            arg_raw(&a, pt, pl); arg_i32(&a, (int32_t)knn_k);
            PGresult *q = shape_nearest(st,&a,1,1);
            int nq = PQntuples(q);
            for (int r = 0; r < nq; r++) {
                lp_id id; memcpy(id.b, PQgetvalue(q, r, 0), 16);
                if (!lp_id_eq(&id, &st->prompt) && !lp_id_eq(&id, &anc[0]) && lp_tier0_codepoint(T0, &id) < 0)
                    lp_idmap_put(cand_map, &id, NULL);
            }
            PQclear(q); args_free(&a);
        }
    } else {
        /* Multi-anchor relaxation nominates tier-3+ trajectories: use masked 4D kNN
         * when firmware specifies explicit mask banks, otherwise use index-only
         * Hilbert-accelerated 4D kNN (LP_SQL_SHAPE_NEAREST_ENTITIES) to avoid
         * forcing heap mask fetches across 300M+ rows. */
        Args a = {0};
        arg_raw(&a, pt, pl); arg_i32(&a, (int32_t)knn_k);
        PGresult *q = shape_nearest(st,&a,3,0);
        int nq = PQntuples(q);
        for (int r = 0; r < nq; r++) {
            lp_id id; memcpy(id.b, PQgetvalue(q, r, 0), 16);
            if (!lp_id_eq(&id, &st->prompt) && lp_tier0_codepoint(T0, &id) < 0)
                lp_idmap_put(cand_map, &id, NULL);
        }
        PQclear(q); args_free(&a);
    }

    int nk = (int)lp_idmap_count(cand_map);
    if (nk <= 0 || !require_probes(st, 1)) {
        lp_idmap_free(cand_map); lp_free(anc); lp_free(occ_of);
        return 0;
    }
    lp_id *gid = lp_alloc((size_t)nk * sizeof *gid);
    memcpy(gid, lp_idmap_keys(cand_map), (size_t)nk * sizeof *gid);
    lp_idmap_free(cand_map);

    /* When relaxing a single uncovered word form (tier-1), rank nominated words
     * by exact ordered 4D curve distance (Fréchet/DTW/EDR/Hausdorff) over their
     * character trajectories so anagrams ("dog" vs "god") separate geometrically
     * before probing their Plane-4 attestations. */
    if (nanc == 1 && nk > 1) {
        int np_w = 0;
        Hold *wp = paths_of(st->pg, gid, nk, &np_w);
        st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)np_w;
        int np_a = 0;
        Hold *ap = require_probes(st, 1) ? paths_of(st->pg, &anc[0], 1, &np_a) : NULL;
        if (ap) { st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)np_a; }
        if (np_a > 0 && np_w > 0) {
            size_t nav = lp_path_ids(ap[0].path, (size_t)ap[0].path_len, NULL, 0);
            if (nav >= 2) {
                lp_id *av = lp_alloc(nav * sizeof *av);
                lp_path_ids(ap[0].path, (size_t)ap[0].path_len, av, nav);
                Curve *wc = NULL;
                int nwc = lp_program_shape_measured(st, av, (int)nav, NULL, wp, np_w, &wc);
                if (nwc > 0) {
                    gid = lp_realloc(gid,(size_t)nwc * sizeof *gid);
                    nk = 0;
                    for (int i = 0; i < nwc; i++) {
                        gid[nk++] = wc[i].id;
                        if (distances) {
                            bool fresh;
                            double *d = lp_idmap_get(distances, &wc[i].id, &fresh);
                            if (fresh || wc[i].d < *d) *d = wc[i].d;
                        }
                    }
                    for (int i = 0; i < nwc; i++) free(wc[i].v);
                    free(wc);
                }
                lp_free(av);
            }
        }
        holds_free(ap, np_a);
        holds_free(wp, np_w);
    }

    int *hub = lp_zalloc((size_t)nk * 2 * sizeof *hub);
    int nh = 0;
    ForwardHolders batch=forward_holders(st->pg,gid,nk,fw->fan,
        st->witness_scope,st->nwitness_scope,st->witness_scoped,hub,nanc==1 ? 1 : 2,form);
    Hold *h=batch.rows;
    nh=batch.n;
    st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nh;
    int added = 0;
    if (nh > 0) {
        int before = fd->n;
        int *seq = lp_alloc((size_t)nk * sizeof *seq);
        int *pos = lp_alloc((size_t)nk * sizeof *pos);
        for (int i = 0; i < nk; i++) { seq[i] = i; pos[i] = occ_of[0]; }
        couple_ingest_holds(st, fd, h, nh, hub, gid, seq, nk, pos, nanc == 1 ? R_CLAIM : R_CONTAIN);
        lp_free(seq); lp_free(pos);
        added = fd->n - before;
        if (distances && nanc >= 2) {
            Curve *curves = NULL;
            int ncv = shape_measured_mode(st, anc, nanc, occ_of, h, nh, 1, &curves);
            record_form_distances(distances,curves,ncv);
        }
    }
    forward_holders_free(&batch);
    lp_free(hub); lp_free(gid); lp_free(anc); lp_free(occ_of);
    return added;
}

