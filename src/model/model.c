/* laplace model: assimilate a transformer checkpoint into two-sided entity-pair circuits + orthonormal factor bases
 * (lp_gram_schmidt) with structured per-layer/per-head provenance and zero raw weight bytes retained. */
#include "model_internal.h"
#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mkl.h>
#include <mkl_lapacke.h>

static double half_normal_median_unit(void){
    static double cached = 0.0;
    if (cached > 0.0) return cached;
    double lo = 0.0, hi = 2.0, inv_s2 = 1.0 / sqrt(2.0);
    for (int it = 0; it < 60; it++) {
        double mid = 0.5 * (lo + hi);
        if (erf(mid * inv_s2) < 0.5) lo = mid;
        else hi = mid;
    }
    cached = 0.5 * (lo + hi);
    return cached;
}

static TwoSidedCal calibrate_two_sided(const float *A, size_t m, const float *B, size_t n, size_t r,
                                       float scale, float user_zmin){
    TwoSidedCal cal = { .z_pos = user_zmin, .z_neg = user_zmin, .excess_pos = 1.0, .excess_neg = 1.0, .r_eff = 1.0 };
    if (!m || !n || !r) return cal;

    size_t nsamp = m < 64u ? m : (m / 64u > 64u ? (m / 64u < 256u ? m / 64u : 256u) : 64u);
    if (nsamp > m) nsamp = m;

    float *As = malloc(sizeof(float) * nsamp * r);
    for (size_t s = 0; s < nsamp; s++) {
        size_t ri = (s * m) / nsamp;
        memcpy(As + s * r, A + ri * r, sizeof(float) * r);
    }

    if (r <= 512u) {
        double *Ad = malloc(sizeof(double) * nsamp * r);
        double *G = calloc(r * r, sizeof(double));
        double *ev = malloc(sizeof(double) * r);
        for (size_t i = 0; i < nsamp * r; i++) Ad[i] = (double)As[i];
        cblas_dgemm(CblasRowMajor, CblasTrans, CblasNoTrans, (MKL_INT)r, (MKL_INT)r, (MKL_INT)nsamp,
                    1.0 / (double)nsamp, Ad, (MKL_INT)r, Ad, (MKL_INT)r, 0.0, G, (MKL_INT)r);
        if (LAPACKE_dsyevd(LAPACK_ROW_MAJOR, 'N', 'U', (lapack_int)r, G, (lapack_int)r, ev) == 0) {
            double tr = 0.0;
            for (size_t k = 0; k < r; k++) if (ev[k] > 0.0) tr += ev[k];
            if (tr > 0.0) {
                double H = 0.0;
                for (size_t k = 0; k < r; k++) {
                    if (ev[k] > 0.0) {
                        double p = ev[k] / tr;
                        H -= p * log(p);
                    }
                }
                cal.r_eff = exp(H);
            }
        }
        free(Ad); free(G); free(ev);
    } else {
        cal.r_eff = sqrt((double)r);
    }

    float *tile = malloc(sizeof(float) * nsamp * n);
    cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, (MKL_INT)nsamp, (MKL_INT)n, (MKL_INT)r,
                scale, As, (MKL_INT)r, B, (MKL_INT)r, 0.0f, tile, (MKL_INT)n);

    size_t max_pts = nsamp * n;
    size_t stride_c = max_pts > 65536u ? (max_pts / 65536u) : 1u;
    size_t cap_dev = max_pts / stride_c + nsamp + 16u;
    double *pos_u = malloc(sizeof(double) * cap_dev);
    double *neg_u = malloc(sizeof(double) * cap_dev);
    size_t np = 0, nn = 0;

    for (size_t s = 0; s < nsamp; s++) {
        size_t ri = (s * m) / nsamp;
        const float *row = tile + s * n;
        double s1 = 0.0, s2 = 0.0;
        for (size_t j = 0; j < n; j++) { s1 += row[j]; s2 += (double)row[j] * row[j]; }
        double mean = s1 / (double)n;
        double var = s2 / (double)n - mean * mean;
        if (!(var > 0.0)) continue;
        double inv_sd = 1.0 / sqrt(var);
        for (size_t j = s % stride_c; j < n; j += stride_c) {
            if (m == n && j == ri) continue;
            double z = ((double)row[j] - mean) * inv_sd;
            if (z > 0.0 && np < cap_dev) pos_u[np++] = z;
            else if (z < 0.0 && nn < cap_dev) neg_u[nn++] = -z;
        }
    }

    double q75 = half_normal_median_unit();
    double n_eff = cal.r_eff + 1.0;
    double sq_n = sqrt((double)n);
    if (sq_n > n_eff) n_eff = sq_n;
    if (n_eff < 2.0) n_eff = 2.0;
    double ev_base = sqrt(2.0 * log(n_eff));

    if (np > 0) lp_sort(pos_u, np, sizeof(double), lp_model_cmp_f64_asc);
    if (nn > 0) lp_sort(neg_u, nn, sizeof(double), lp_model_cmp_f64_asc);

    if (user_zmin <= 0.0f) {
        double rho_p = np > 2u ? (pos_u[np / 2u] / q75) : 1.0;
        double rho_n = nn > 2u ? (neg_u[nn / 2u] / q75) : 1.0;
        if (!(rho_p > 0.0) || !isfinite(rho_p)) rho_p = 1.0;
        if (!(rho_n > 0.0) || !isfinite(rho_n)) rho_n = 1.0;
        cal.z_pos = (float)(rho_p * ev_base);
        cal.z_neg = (float)(rho_n * ev_base);
    }

    if (np > 0) {
        double sum_ex = 0.0; size_t cnt_ex = 0;
        for (size_t i = np; i > 0; i--) {
            if (pos_u[i - 1u] <= (double)cal.z_pos) break;
            sum_ex += pos_u[i - 1u] - (double)cal.z_pos;
            cnt_ex++;
        }
        if (cnt_ex > 0 && sum_ex > 0.0) cal.excess_pos = sum_ex / (double)cnt_ex;
        else if (pos_u[np - 1u] > 0.0) cal.excess_pos = pos_u[np / 2u] / q75;
    }
    if (nn > 0) {
        double sum_ex = 0.0; size_t cnt_ex = 0;
        for (size_t i = nn; i > 0; i--) {
            if (neg_u[i - 1u] <= (double)cal.z_neg) break;
            sum_ex += neg_u[i - 1u] - (double)cal.z_neg;
            cnt_ex++;
        }
        if (cnt_ex > 0 && sum_ex > 0.0) cal.excess_neg = sum_ex / (double)cnt_ex;
        else if (neg_u[nn - 1u] > 0.0) cal.excess_neg = neg_u[nn / 2u] / q75;
    }
    if (!(cal.excess_pos > 0.0) || !isfinite(cal.excess_pos)) cal.excess_pos = 1.0;
    if (!(cal.excess_neg > 0.0) || !isfinite(cal.excess_neg)) cal.excess_neg = 1.0;

    free(pos_u); free(neg_u); free(tile); free(As);
    return cal;
}

static size_t rowsig_calibrated(const float *A, size_t m, const float *B, size_t n, size_t r,
                                float scale, float user_zmin, uint32_t cap,
                                lp_rowsig_hit *pos, size_t hcap, lp_rowsig_stats *pst,
                                lp_rowsig_hit *neg, size_t *nneg_out, lp_rowsig_stats *nst,
                                TwoSidedCal *cal_out){
    TwoSidedCal cal = calibrate_two_sided(A, m, B, n, r, scale, user_zmin);
    if (cal_out) *cal_out = cal;
    size_t npos = lp_rowsig(A, m, B, n, r, scale, cal.z_pos, cap, pos, hcap, pst);
    *nneg_out = neg ? lp_rowsig(A, m, B, n, r, -scale, cal.z_neg, cap, neg, hcap, nst) : 0;
    return npos;
}

static Tok *V; static size_t NV;
static double FLOPS_TOTAL, SECS_TOTAL;
static uint64_t KEPT_TOTAL, ROWS_TOTAL;
static int sample_rows[16]; static int nsample;

static void report(const char *name, const lp_rowsig_stats *pst, const lp_rowsig_stats *nst,
                   const TwoSidedCal *cal, double secs,
                   const lp_rowsig_hit *pos, size_t npos, const lp_rowsig_hit *neg, size_t nneg,
                   int rows_are_tokens, const ModelCal *mc){
    double flops = pst->flops + (nst ? nst->flops : 0.0);
    FLOPS_TOTAL += flops; SECS_TOTAL += secs; KEPT_TOTAL += npos + nneg; ROWS_TOTAL += pst->rows;
    printf("  %-12s %7.2f s %7.1f GFLOP/s   z+(%.2f) %'7zu  z-(%.2f) %'7zu  r_eff %5.1f\n",
           name, secs, secs > 0 ? flops / secs / 1e9 : 0.0,
           cal->z_pos, npos, cal->z_neg, nneg, cal->r_eff);
    if (!rows_are_tokens) return;
    for (int q = 0; q < nsample; q++) {
        int row = sample_rows[q];
        uint32_t raw_r = (mc && mc->enabled) ? mc->active_to_raw[row] : (uint32_t)row;
        printf("      %-10s ->", V[raw_r].text);
        int shown = 0;
        for (size_t i = 0; i < npos && shown < 6; i++) {
            if ((int)pos[i].row == row) {
                uint32_t raw_c = (mc && mc->enabled) ? mc->active_to_raw[pos[i].col] : pos[i].col;
                printf(" +%s(%.1f)", V[raw_c].text, pos[i].z);
                shown++;
            }
        }
        for (size_t i = 0; i < nneg && shown < 10; i++) {
            if ((int)neg[i].row == row) {
                uint32_t raw_c = (mc && mc->enabled) ? mc->active_to_raw[neg[i].col] : neg[i].col;
                printf(" -%s(%.1f)", V[raw_c].text, neg[i].z);
                shown++;
            }
        }
        putchar('\n');
    }
}

static Ref r_num_scalar(size_t val){
    char vb[32]; int vl = snprintf(vb, sizeof vb, "%zu", val);
    Ref r = text_ref(CTX[0], (const uint8_t *)vb, (size_t)vl);
    r.said = 0;
    return r;
}

static Ref record_scalar_fact(File *mf, Ref subj, const char *key, size_t val){
    Ref kr = text_ref(CTX[0], (const uint8_t *)key, strlen(key));
    Ref vr = r_num_scalar(val);
    Ref p3[3] = { subj, kr, vr }; p3[0].said = p3[1].said = p3[2].said = 0;
    Ref cl = said_claim(compose(p3, 3, ref_above(p3, 3)));
    cl.outcome = (uint8_t)lp_outcome_of(1.0, &cl.spare);
    Event ev = { .claim = cl.id, .witnessed = cl.id, .score = 1.0f, .enter_rating = 1500.0f, .kind = EV_CLAIM };
    ev_push(&mf->ev, &ev);
    return cl;
}

typedef struct {
    LpMoldPlaneKind kind;
    char            tag[64];
    int            *rows;
    int            *cols;
    double         *weights;
    size_t          n, cap;
} AssimPlane;

typedef struct {
    AssimPlane *planes;
    size_t      n_planes, cap_planes;
    size_t     *head_planes;
    size_t     *ffn_planes;
    size_t      lm_plane;
} AssimExport;

static size_t assim_export_plane(AssimExport *ae, LpMoldPlaneKind kind, const char *tag){
    for (size_t i = 0; i < ae->n_planes; i++) {
        if (ae->planes[i].kind == kind && !strcmp(ae->planes[i].tag, tag)) return i;
    }
    if (ae->n_planes == ae->cap_planes) {
        ae->cap_planes = ae->cap_planes ? ae->cap_planes * 2u : 16u;
        ae->planes = xrealloc(ae->planes, sizeof(*ae->planes) * ae->cap_planes);
    }
    size_t idx = ae->n_planes++;
    AssimPlane *p = &ae->planes[idx];
    memset(p, 0, sizeof *p);
    p->kind = kind;
    snprintf(p->tag, sizeof p->tag, "%s", tag);
    return idx;
}

static void assim_push_edge(AssimPlane *ap, int r, int c, double w){
    if (!ap || r == c || !isfinite(w) || w == 0.0) return;
    if (ap->n == ap->cap) {
        ap->cap = ap->cap ? ap->cap * 2u : 512u;
        ap->rows = xrealloc(ap->rows, sizeof *ap->rows * ap->cap);
        ap->cols = xrealloc(ap->cols, sizeof *ap->cols * ap->cap);
        ap->weights = xrealloc(ap->weights, sizeof *ap->weights * ap->cap);
    }
    ap->rows[ap->n] = r;
    ap->cols[ap->n] = c;
    ap->weights[ap->n] = w;
    ap->n++;
}

static void assim_export_free(AssimExport *ae){
    if (!ae) return;
    for (size_t i = 0; i < ae->n_planes; i++) {
        free(ae->planes[i].rows);
        free(ae->planes[i].cols);
        free(ae->planes[i].weights);
    }
    free(ae->planes);
    free(ae->head_planes);
    free(ae->ffn_planes);
    memset(ae, 0, sizeof *ae);
}

static const char *canonical_circuit_relation(const char *plane){
    if (!plane) return "cooccurs";
    if (!strcmp(plane, "qk")) return "attends";
    if (!strcmp(plane, "ov")) return "projects";
    if (!strcmp(plane, "ffn")) return "transforms";
    if (!strcmp(plane, "direct")) return "predicts";
    return "cooccurs";
}

static Ref build_provenance_meta(const char *plane, int layer, int head){
    Ref pr = text_ref(CTX[0], (const uint8_t *)plane, strlen(plane)); pr.said = 0;
    if (layer < 0) return pr;
    Ref lk = text_ref(CTX[0], (const uint8_t *)"layer", 5); lk.said = 0;
    Ref lv = r_num_scalar((size_t)layer);
    if (head < 0) {
        Ref p3[3] = { pr, lk, lv };
        Ref t = compose(p3, 3, ref_above(p3, 3));
        t.said = LP_SAID_TUPLE;
        return t;
    }
    Ref hk = text_ref(CTX[0], (const uint8_t *)"head", 4); hk.said = 0;
    Ref hv = r_num_scalar((size_t)head);
    Ref p5[5] = { pr, lk, lv, hk, hv };
    Ref t = compose(p5, 5, ref_above(p5, 5));
    t.said = LP_SAID_TUPLE;
    return t;
}

static size_t build_orthonormal_factor_trajectories(const float *W_rows, size_t m_rows, size_t D,
                                                    const float *E_norm, size_t NA, const ModelCal *mc,
                                                    Ref *out_trajs, size_t max_trajs){
    if (!W_rows || !E_norm || !m_rows || !D || !NA || !max_trajs) return 0;
    size_t take = m_rows < max_trajs ? m_rows : max_trajs;
    if (take > D) take = D;

    typedef struct { size_t idx; double n2; } RowE;
    RowE *re = malloc(sizeof(RowE) * m_rows);
    for (size_t i = 0; i < m_rows; i++) {
        const float *r = W_rows + i * D;
        double s = 0.0;
        for (size_t k = 0; k < D; k++) s += (double)r[k] * r[k];
        re[i] = (RowE){ i, s };
    }
    for (size_t i = 0; i < take; i++) {
        size_t best = i;
        for (size_t j = i + 1u; j < m_rows; j++) if (re[j].n2 > re[best].n2) best = j;
        if (best != i) { RowE tmp = re[i]; re[i] = re[best]; re[best] = tmp; }
    }

    double *basis = malloc(sizeof(double) * take * D);
    for (size_t i = 0; i < take; i++) {
        const float *src = W_rows + re[i].idx * D;
        for (size_t k = 0; k < D; k++) basis[i * D + k] = (double)src[k];
    }
    free(re);

    size_t rank = lp_model_orthonormalize_factor_basis(basis, take, D);
    if (!rank) { free(basis); return 0; }

    float *Bf = malloc(sizeof(float) * rank * D);
    float *proj = malloc(sizeof(float) * rank * NA);
    for (size_t i = 0; i < rank * D; i++) Bf[i] = (float)basis[i];
    cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, (MKL_INT)rank, (MKL_INT)NA, (MKL_INT)D,
                1.0f, Bf, (MKL_INT)D, E_norm, (MKL_INT)D, 0.0f, proj, (MKL_INT)NA);

    size_t n_built = 0;
    enum { FAC_SPAN = 8 };
    for (size_t f = 0; f < rank; f++) {
        const float *sc = proj + f * NA;
        size_t top_idx[FAC_SPAN];
        float top_val[FAC_SPAN];
        size_t nt = 0;
        for (size_t t = 0; t < NA; t++) {
            uint32_t raw_t = (mc && mc->enabled) ? mc->active_to_raw[t] : (uint32_t)t;
            if (!V[raw_t].text || V[raw_t].kind != 0) continue;
            float v = sc[t];
            if (nt < FAC_SPAN) {
                size_t pos = nt++;
                while (pos > 0 && top_val[pos - 1u] < v) {
                    top_val[pos] = top_val[pos - 1u]; top_idx[pos] = top_idx[pos - 1u]; pos--;
                }
                top_val[pos] = v; top_idx[pos] = raw_t;
            } else if (v > top_val[FAC_SPAN - 1u]) {
                size_t pos = FAC_SPAN - 1u;
                while (pos > 0 && top_val[pos - 1u] < v) {
                    top_val[pos] = top_val[pos - 1u]; top_idx[pos] = top_idx[pos - 1u]; pos--;
                }
                top_val[pos] = v; top_idx[pos] = raw_t;
            }
        }
        if (nt >= 2u) {
            Ref parts[FAC_SPAN];
            size_t u = 0;
            for (size_t k = 0; k < nt; k++) {
                int dup = 0;
                for (size_t prev = 0; prev < u; prev++) if (lp_id_eq(&parts[prev].id, &V[top_idx[k]].ref.id)) { dup = 1; break; }
                if (!dup) { parts[u] = V[top_idx[k]].ref; parts[u++].said = 0; }
            }
            if (u >= 2u) {
                /* Promote as a first-class ordered content trajectory (said = 0) so
                 * physicality_paths GIN indexes its ordered constituents directly. */
                Ref tr = compose(parts, (uint32_t)u, ref_above(parts, u));
                tr.said = 0;
                out_trajs[n_built++] = tr;
            }
        }
    }

    free(proj); free(Bf); free(basis);
    return n_built;
}

static int head_is_pruned(const ModelHeadReport *rep){
    return rep && (rep->status == LP_HEAD_PRUNED_FORM ||
                   rep->status == LP_HEAD_PRUNED_SINK ||
                   rep->status == LP_HEAD_PRUNED_NOISE);
}

static Ref record_circuit_polarity(File *mf, const ModelCal *mc, ModelHeadReport *rep,
                                   const char *plane, int layer, int head,
                                   const lp_rowsig_hit *pos, size_t npos,
                                   const lp_rowsig_hit *neg, size_t nneg,
                                   const TwoSidedCal *cal,
                                   const Ref *factor_trajs, size_t n_factors,
                                   AssimPlane *export_plane){
    if (mc && mc->enabled && head_is_pruned(rep)) {
        rep->emitted_claims = 0;
        rep->emitted_trajs = 0;
        return (Ref){ 0 };
    }

    const char *sem_rel = canonical_circuit_relation(plane);
    Ref rel = { 0 };
    double cal_gain = 1.0;
    if (mf) {
        if (mc && mc->enabled && rep && rep->status == LP_HEAD_ALIGNED &&
            rep->best_pred_idx >= 0 && (size_t)rep->best_pred_idx < mc->n_preds &&
            mc->preds[rep->best_pred_idx].full_text && mc->preds[rep->best_pred_idx].text_exact) {
            const ModelPredInfo *pi = &mc->preds[rep->best_pred_idx];
            rel = text_ref(CTX[0], (const uint8_t *)pi->full_text, pi->full_len);
            cal_gain = 1.0 - exp(-rep->best_lift / 4.0);
            if (cal_gain < 0.35) cal_gain = 0.35;
        } else {
            rel = text_ref(CTX[0], (const uint8_t *)sem_rel, strlen(sem_rel));
            if (mc && mc->enabled && rep && rep->overall_lift > 0.0) {
                cal_gain = 1.0 - exp(-rep->overall_lift / 3.0);
                if (cal_gain < 0.25) cal_gain = 0.25;
            }
        }
    }
    Ref prov = mf ? build_provenance_meta(plane, layer, head) : (Ref){ 0 };
    size_t total = npos + nneg;
    Ref *claims = mf ? malloc(sizeof(Ref) * (total ? total : 1u)) : NULL;
    size_t nc = 0;

    for (int side = 0; side < 2; side++) {
        const lp_rowsig_hit *h = side == 0 ? pos : neg;
        size_t nh = side == 0 ? npos : nneg;
        float z_thr = side == 0 ? cal->z_pos : cal->z_neg;
        double ex_scale = side == 0 ? cal->excess_pos : cal->excess_neg;
        for (size_t i = 0; i < nh; i++) {
            uint32_t ar = h[i].row, ac = h[i].col;
            uint32_t r = (mc && mc->enabled) ? (ar < mc->n_active ? mc->active_to_raw[ar] : (uint32_t)NV) : ar;
            uint32_t c = (mc && mc->enabled) ? (ac < mc->n_active ? mc->active_to_raw[ac] : (uint32_t)NV) : ac;
            if (r >= NV || c >= NV || r == c || !V[r].text || !V[c].text || V[r].kind != 0 || V[c].kind != 0) continue;
            if (lp_id_eq(&V[r].ref.id, &V[c].ref.id)) continue;
            double dz = (double)h[i].z - (double)z_thr;
            if (dz < 0.0) dz = 0.0;
            double tail_p = 1.0 - exp(-dz / ex_scale);
            double half_span = 0.5 * cal_gain * (tail_p > 0.0 ? tail_p : (1.0 - exp(-1.0 / (ex_scale + 1.0))));
            double sc = side == 0 ? (0.5 + half_span) : (0.5 - half_span);
            if (export_plane) {
                double signed_w = side == 0 ? sc : -(1.0 - sc);
                assim_push_edge(export_plane, (int)r, (int)c, signed_w);
            }
            if (!mf) continue;
            Ref p3[3] = { V[r].ref, rel, V[c].ref }; p3[0].said = p3[1].said = p3[2].said = 0;
            Ref cl = said_claim(compose(p3, 3, ref_above(p3, 3)));
            cl.outcome = (uint8_t)lp_outcome_of(sc, &cl.spare);
            Event ev = { .claim = cl.id, .witnessed = cl.id, .score = (float)sc, .enter_rating = 1500.0f, .kind = EV_CLAIM };
            ev_push(&mf->ev, &ev);
            claims[nc++] = cl;
        }
    }

    if (rep) {
        rep->emitted_claims = mf ? nc : (npos + nneg);
        rep->emitted_trajs = n_factors;
    }

    Ref out = prov;
    if (mf && (nc || n_factors)) {
        Ref items[3];
        size_t ni = 0;
        items[ni++] = said_metadata(prov);
        if (n_factors > 0) {
            Ref fblk = n_factors == 1u ? factor_trajs[0] : compose(factor_trajs, (uint32_t)n_factors, ref_above(factor_trajs, n_factors));
            fblk.said = 0;
            items[ni++] = fblk;
        }
        if (nc > 0) items[ni++] = lp_model_blocks_of(claims, nc);
        out = said_record(compose(items, (uint32_t)ni, ref_above(items, ni)));
    }
    free(claims);
    return out;
}

static void record_flow_candidates(int32_t *flow_next, float *flow_z, size_t NA, int layers, int L,
                                   const lp_rowsig_hit *pos, size_t npos){
    if (!flow_next || !flow_z || L < 0 || L >= layers) return;
    for (size_t i = 0; i < npos; i++) {
        uint32_t r = pos[i].row, c = pos[i].col;
        if (r >= NA || c >= NA || r == c) continue;
        size_t slot = (size_t)r * (size_t)layers + (size_t)L;
        if (flow_next[slot] < 0 || pos[i].z > flow_z[slot]) {
            flow_next[slot] = (int32_t)c;
            flow_z[slot] = pos[i].z;
        }
    }
}

static size_t emit_residual_flow_trajectories(File *mf, const ModelCal *mc, size_t NA, int layers,
                                              const int32_t *flow_next, Ref *out_block){
    if (!flow_next || !NA || layers <= 0) return 0;
    size_t max_len = (size_t)layers + 1u;
    Ref *parts = malloc(sizeof(Ref) * max_len);
    Ref *trajs = mf ? malloc(sizeof(Ref) * NA) : NULL;
    size_t n_flow = 0;

    for (size_t r = 0; r < NA; r++) {
        uint32_t raw_r = (mc && mc->enabled) ? mc->active_to_raw[r] : (uint32_t)r;
        if (raw_r >= NV || !V[raw_r].text || V[raw_r].kind != 0) continue;
        size_t u = 0;
        parts[u] = V[raw_r].ref; parts[u++].said = 0;
        for (int L = 0; L < layers; L++) {
            int32_t nxt = flow_next[r * (size_t)layers + (size_t)L];
            if (nxt < 0 || (size_t)nxt >= NA) continue;
            uint32_t raw_c = (mc && mc->enabled) ? mc->active_to_raw[nxt] : (uint32_t)nxt;
            if (raw_c >= NV || !V[raw_c].text || V[raw_c].kind != 0) continue;
            /* Deduplicate consecutive identity stays while preserving return loops across depth. */
            if (lp_id_eq(&parts[u - 1u].id, &V[raw_c].ref.id)) continue;
            parts[u] = V[raw_c].ref; parts[u++].said = 0;
        }
        if (u >= 3u || (layers == 1 && u >= 2u)) {
            if (mf) {
                Ref tr = compose(parts, (uint32_t)u, ref_above(parts, u));
                tr.said = 0;
                trajs[n_flow] = tr;
            }
            n_flow++;
        }
    }
    if (mf && n_flow > 0 && out_block) {
        Ref tag = text_ref(CTX[0], (const uint8_t *)"residual_flow", 13);
        Ref items[2] = { said_metadata(tag), lp_model_blocks_of(trajs, n_flow) };
        *out_block = said_record(compose(items, 2, ref_above(items, 2)));
    }
    free(trajs);
    free(parts);
    return n_flow;
}

int cmd_model(int argc, char **argv){
    setlocale(LC_NUMERIC, "en_US.UTF-8");
    if (argc >= 2 && !strcmp(argv[1], "diff")) return lp_cmd_model_diff(argc, argv);
    if (argc < 2) {
        fprintf(stderr, "usage: laplace model <model_dir_or_gguf | diff A B> [-d conninfo] [--ingest] [--calibrate | --no-calibrate] [--export out.gguf] [--witness name] [--layers N] [--z zmin] [--cap K] [--sample word ...]\n");
        return 2;
    }
    const char *dir = argv[1], *conninfo = laplace_db(), *wname = NULL, *export_path = NULL;
    int layers = -1, do_ingest = 0, cal_flag = -1; float zmin = 0.0f; uint32_t cap = 64; const char *samples[16]; int nsamp = 0;
    for (int a = 2; a < argc; a++) {
        if (!strcmp(argv[a], "-d") && a + 1 < argc) conninfo = argv[++a];
        else if (!strcmp(argv[a], "--ingest")) do_ingest = 1;
        else if (!strcmp(argv[a], "--calibrate")) cal_flag = 1;
        else if (!strcmp(argv[a], "--no-calibrate")) cal_flag = 0;
        else if (!strcmp(argv[a], "--export") && a + 1 < argc) export_path = argv[++a];
        else if (!strcmp(argv[a], "--witness") && a + 1 < argc) wname = argv[++a];
        else if (!strcmp(argv[a], "--layers") && a + 1 < argc) layers = atoi(argv[++a]);
        else if (!strcmp(argv[a], "--z") && a + 1 < argc) zmin = (float)atof(argv[++a]);
        else if (!strcmp(argv[a], "--cap") && a + 1 < argc) cap = (uint32_t)atoi(argv[++a]);
        else if (!strcmp(argv[a], "--sample")) {
            while (a + 1 < argc && argv[a + 1][0] != '-' && nsamp < 16) samples[nsamp++] = argv[++a];
        } else {
            fprintf(stderr, "laplace model: unrecognized option '%s'\n", argv[a]);
            return 2;
        }
    }
    int do_calibrate = (cal_flag == 1) || (cal_flag == -1 && do_ingest);
    if (!nsamp) { static const char *d[] = { "king", "dog", "Paris", "happy", "run" }; for (int i = 0; i < 5; i++) samples[nsamp++] = d[i]; }
    V = NULL; NV = 0; nsample = 0;
    FLOPS_TOTAL = 0; SECS_TOTAL = 0; KEPT_TOTAL = 0; ROWS_TOTAL = 0;

    double T = now(), t = now();
    if (!lp_mkl_reproducible()) { fprintf(stderr, "laplace model: MKL refused reproducible mode (CNR AVX2, strict)\n"); return 1; }
    tier0_open(NULL);
    lp_text *tx = lp_text_new(T0);
    if (do_ingest) { table_init(); ctx_open(1); }
    printf("laplace model %s\ncpu: %s; MKL threads %d\n", dir, lp_cpu_describe(lp_cpu_features()), mkl_get_max_threads());

    Ckpt ckpt = lp_model_ckpt_open(dir);
    size_t D = 0, NH = 0, NKV = 0, NL = 0, FF = 0, HD = 0; double eps, rope;
    if (lp_model_read_ckpt_geometry(&ckpt, dir, &D, &NH, &NKV, &NL, &FF, &HD, &eps, &rope) != 0) {
        fprintf(stderr, "%s: missing model geometry\n", dir);
        lp_model_ckpt_close(&ckpt); lp_text_free(tx); return 1;
    }
    size_t QDIM = NH * HD;
    if (layers < 0 || (size_t)layers > NL) layers = (int)NL;

    Ref vocab_trunk = { 0 };
    V = lp_model_load_vocab(&ckpt, dir, tx, do_ingest, &NV, &vocab_trunk);
    size_t ntext = 0, nbyte = 0, nspec = 0;
    for (size_t i = 0; i < NV; i++) {
        if (!V[i].text) continue;
        if (V[i].kind == 0) ntext++;
        else if (V[i].kind == 1) nbyte++;
        else nspec++;
    }
    for (int q = 0; q < nsamp; q++) {
        const char *want = samples[q][0] == ' ' ? samples[q] + 1 : samples[q];
        for (size_t i = 0; i < NV; i++) if (V[i].text && V[i].kind == 0 && !strcmp(V[i].text, want)) { sample_rows[nsample++] = (int)i; break; }
    }

    Tensor te = lp_model_ckpt_get(&ckpt, "model.embed_tokens.weight");
    Tensor tu_tmp;
    int has_lm_head = lp_model_ckpt_find_tensor(&ckpt, "lm_head.weight", &tu_tmp);
    Tensor tu = has_lm_head ? tu_tmp : te;
    Tensor tn = lp_model_ckpt_get(&ckpt, "model.norm.weight");
    float *E_raw = lp_model_decode_f32(&te), *U_raw = lp_model_decode_f32(&tu), *gf = lp_model_decode_f32(&tn);
    size_t NT = te.shape[0];
    printf("config: hidden %zu, heads %zu (kv %zu, dim %zu), layers %zu (running %d), ffn %zu; vocabulary %zu: text %zu, byte %zu, special %zu; calibration %s\n",
           D, NH, NKV, HD, NL, layers, FF, NV, ntext, nbyte, nspec,
           do_calibrate ? "substrate-calibrated-two-sided" : (zmin > 0.0f ? "explicit" : "empirical-two-sided"));
    printf("loaded embeddings and unembedding (%s, %s) in %.2f s\n", lp_dtype_name(te.dtype), has_lm_head ? "untied" : "tied", now() - t);

    ModelCal mc; memset(&mc, 0, sizeof mc);
    if (do_calibrate) {
        if (lp_model_cal_init(&mc, conninfo, V, NV < NT ? NV : NT, tx, cal_flag == 1) != 0) {
            if (cal_flag == 1) {
                fprintf(stderr, "laplace model: --calibrate requires a populated PostgreSQL substrate with attested vocab entities\n");
                free(E_raw); free(U_raw); free(gf);
                lp_model_ckpt_close(&ckpt);
                for (size_t i = 0; i < NV; i++) free(V[i].text);
                free(V); V = NULL; NV = 0;
                lp_text_free(tx);
                return 1;
            }
            printf("substrate calibration: skipped (substrate unreachable or fewer than 16 attested vocab entities)\n");
        }
    }
    putchar('\n');

    size_t NA = mc.enabled ? mc.n_active : NT;
    float *E = E_raw, *U = U_raw;
    if (mc.enabled) {
        E = malloc(sizeof(float) * NA * D);
        U = malloc(sizeof(float) * NA * D);
        for (size_t a = 0; a < NA; a++) {
            uint32_t raw_i = mc.active_to_raw[a];
            memcpy(E + a * D, E_raw + (size_t)raw_i * D, sizeof(float) * D);
            memcpy(U + a * D, U_raw + (size_t)raw_i * D, sizeof(float) * D);
        }
        free(E_raw); free(U_raw);
        /* Remap sample_rows into active index space. */
        nsample = 0;
        for (int q = 0; q < nsamp; q++) {
            const char *want = samples[q][0] == ' ' ? samples[q] + 1 : samples[q];
            for (size_t a = 0; a < NA; a++) {
                uint32_t raw_i = mc.active_to_raw[a];
                if (V[raw_i].text && V[raw_i].kind == 0 && !strcmp(V[raw_i].text, want)) {
                    sample_rows[nsample++] = (int)a;
                    break;
                }
            }
        }
    }

    File mf; memset(&mf, 0, sizeof mf);
    Ref *crecs = NULL; size_t ncrecs = 0, ccap = 0;
    if (!wname || !*wname) {
        const char *sl = strrchr(dir, '/'), *bs = strrchr(dir, '\\');
        if (bs && (!sl || bs > sl)) sl = bs;
        wname = (sl && sl[1]) ? sl + 1 : dir;
    }
    if (do_ingest) {
        const lp_trust_class *tc = lp_trust_class_named("AIModelProbe");
        mf.path = dir; mf.witness = text_ref(CTX[0], (const uint8_t *)wname, strlen(wname)); mf.trust = tc ? tc->prior : 0.50;
        ccap = (size_t)layers * (2u * NH + 2u) + 32u; crecs = malloc(sizeof(Ref) * ccap);
        if (vocab_trunk.tier && !mc.enabled) crecs[ncrecs++] = vocab_trunk;
        else if (mc.enabled && NA > 0) {
            Ref *avr = malloc(sizeof(Ref) * NA);
            for (size_t a = 0; a < NA; a++) { avr[a] = V[mc.active_to_raw[a]].ref; avr[a].said = 0; }
            crecs[ncrecs++] = lp_model_blocks_of(avr, NA);
            free(avr);
        }
        Ref cf[6];
        cf[0] = record_scalar_fact(&mf, mf.witness, "hidden_size", D);
        cf[1] = record_scalar_fact(&mf, mf.witness, "num_attention_heads", NH);
        cf[2] = record_scalar_fact(&mf, mf.witness, "num_key_value_heads", NKV);
        cf[3] = record_scalar_fact(&mf, mf.witness, "num_hidden_layers", NL);
        cf[4] = record_scalar_fact(&mf, mf.witness, "intermediate_size", FF);
        cf[5] = record_scalar_fact(&mf, mf.witness, "vocab_size", NA);
        crecs[ncrecs++] = said_record(lp_model_blocks_of(cf, 6));
    }

    size_t hcap = NA * cap;
    lp_rowsig_hit *hits = malloc(sizeof(lp_rowsig_hit) * hcap);
    lp_rowsig_hit *nhits = malloc(sizeof(lp_rowsig_hit) * hcap);
    lp_rowsig_stats pst, nst;
    TwoSidedCal cal;
    size_t nneg = 0;

    AssimExport aexp; memset(&aexp, 0, sizeof aexp);
    size_t n_exp_layers = layers > 0 ? (size_t)layers : 1u;
    if (export_path) {
        aexp.head_planes = calloc(n_exp_layers * NH, sizeof(size_t));
        aexp.ffn_planes = calloc(n_exp_layers, sizeof(size_t));
        (void)assim_export_plane(&aexp, LP_MOLD_PLANE_METRIC, "metric:embed");
        aexp.lm_plane = assim_export_plane(&aexp, LP_MOLD_PLANE_TRAJECTORY, "trajectory");
    }
    File *mfp = do_ingest ? &mf : NULL;

    float *X = malloc(sizeof(float) * NA * D), *Enorm = malloc(sizeof(float) * NA * D);
    float *H = malloc(sizeof(float) * NA * D), *Ug = malloc(sizeof(float) * NA * D);
    memcpy(H, E, sizeof(float) * NA * D);
    memcpy(Enorm, E, sizeof(float) * NA * D);
    lp_model_unit_rows(Enorm, NA, D);
    #pragma omp parallel for
    for (size_t i = 0; i < NA; i++) for (size_t k = 0; k < D; k++) Ug[i * D + k] = U[i * D + k] * gf[k];

    int32_t *flow_next = (layers > 0 && (do_ingest || mc.enabled)) ? malloc(sizeof(int32_t) * NA * (size_t)layers) : NULL;
    float *flow_z = flow_next ? calloc(NA * (size_t)layers, sizeof(float)) : NULL;
    if (flow_next) for (size_t i = 0; i < NA * (size_t)layers; i++) flow_next[i] = -1;

    printf("== circuits (empirically calibrated two-sided significance + lp_gram_schmidt orthonormal factor trajectories)\n");
    memcpy(X, Enorm, sizeof(float) * NA * D);
    t = now();
    size_t nh = rowsig_calibrated(X, NA, X, NA, D, 1.0f, zmin, cap, hits, hcap, &pst, nhits, &nneg, &nst, &cal);
    report("embed", &pst, &nst, &cal, now() - t, hits, nh, nhits, nneg, 1, &mc);
    ModelHeadReport *erep = mc.enabled ? lp_model_cal_evaluate(&mc, "embed", -1, -1, hits, nh, nhits, nneg, &cal) : NULL;
    if (do_ingest || export_path || erep) {
        AssimPlane *ep = export_path ? &aexp.planes[assim_export_plane(&aexp, LP_MOLD_PLANE_METRIC, "metric:embed")] : NULL;
        Ref r = record_circuit_polarity(mfp, &mc, erep, "embed", -1, -1, hits, nh, nhits, nneg, &cal, NULL, 0, ep);
        if (do_ingest && r.tier) crecs[ncrecs++] = r;
    }

    lp_model_rmsnorm_rows(E, X, NA, D, NULL, eps);
    t = now();
    nh = rowsig_calibrated(X, NA, Ug, NA, D, 1.0f, zmin, cap, hits, hcap, &pst, nhits, &nneg, &nst, &cal);
    report("direct", &pst, &nst, &cal, now() - t, hits, nh, nhits, nneg, 1, &mc);
    ModelHeadReport *drep = mc.enabled ? lp_model_cal_evaluate(&mc, "direct", -1, -1, hits, nh, nhits, nneg, &cal) : NULL;
    if (do_ingest || export_path || drep) {
        AssimPlane *ep = export_path ? &aexp.planes[aexp.lm_plane] : NULL;
        Ref r = record_circuit_polarity(mfp, &mc, drep, "direct", -1, -1, hits, nh, nhits, nneg, &cal, NULL, 0, ep);
        if (do_ingest && r.tier) crecs[ncrecs++] = r;
    }

    float *Q = malloc(sizeof(float) * NA * (QDIM > FF ? QDIM : FF));
    float *K = malloc(sizeof(float) * NA * NKV * HD), *Vv = malloc(sizeof(float) * NA * NKV * HD);
    float *Ah = malloc(sizeof(float) * NA * HD), *Bh = malloc(sizeof(float) * NA * HD), *Mh = malloc(sizeof(float) * NA * HD);
    float *Wo_h = malloc(sizeof(float) * D * HD), *Wo_ht = malloc(sizeof(float) * HD * D);
    float *Vfull = malloc(sizeof(float) * NA * QDIM), *Oproj = malloc(sizeof(float) * NA * D);

    for (int L = 0; L < layers; L++) {
        char nm[256], cname[64], ptag[64];
        double tl = now();
        snprintf(nm, sizeof nm, "model.layers.%d.input_layernorm.weight", L); Tensor tg = lp_model_ckpt_get(&ckpt, nm); float *g = lp_model_decode_f32(&tg);
        lp_model_rmsnorm_rows(H, X, NA, D, g, eps); free(g);
        snprintf(nm, sizeof nm, "model.layers.%d.self_attn.q_proj.weight", L); Tensor tq = lp_model_ckpt_get(&ckpt, nm); float *Wq = lp_model_decode_f32(&tq);
        snprintf(nm, sizeof nm, "model.layers.%d.self_attn.k_proj.weight", L); Tensor tk = lp_model_ckpt_get(&ckpt, nm); float *Wk = lp_model_decode_f32(&tk);
        snprintf(nm, sizeof nm, "model.layers.%d.self_attn.v_proj.weight", L); Tensor tv = lp_model_ckpt_get(&ckpt, nm); float *Wv = lp_model_decode_f32(&tv);
        snprintf(nm, sizeof nm, "model.layers.%d.self_attn.o_proj.weight", L); Tensor to = lp_model_ckpt_get(&ckpt, nm); float *Wo = lp_model_decode_f32(&to);
        lp_model_mm_abt(X, Wq, Q, NA, QDIM, D); lp_model_mm_abt(X, Wk, K, NA, NKV * HD, D); lp_model_mm_abt(X, Wv, Vv, NA, NKV * HD, D);
        double tproj = now() - tl; uint64_t a4q = 0, a4o = 0, rq = 0; double sq = 0, so = 0, fq = 0, fo = 0;

        for (size_t h = 0; h < NH; h++) {
            size_t kv = h / (NH / NKV);
            lp_model_cols(Q, NA, QDIM, h * HD, HD, Ah); lp_model_cols(K, NA, NKV * HD, kv * HD, HD, Bh);
            t = now();
            nh = rowsig_calibrated(Ah, NA, Bh, NA, HD, 1.0f / sqrtf((float)HD), zmin, cap, hits, hcap, &pst, nhits, &nneg, &nst, &cal);
            double dt = now() - t;
            sq += dt; fq += pst.flops + nst.flops; a4q += pst.above[1] + nst.above[1]; rq += pst.rows;
            snprintf(cname, sizeof cname, "L%d.H%zu.qk", L, h);
            if (L == 0 && h < 2) { report(cname, &pst, &nst, &cal, dt, hits, nh, nhits, nneg, 1, &mc); FLOPS_TOTAL -= pst.flops + nst.flops; SECS_TOTAL -= dt; }

            size_t exp_hp = 0;
            if (export_path) {
                snprintf(ptag, sizeof ptag, "relation:L%d.H%zu", L, h);
                exp_hp = assim_export_plane(&aexp, LP_MOLD_PLANE_RELATION, ptag);
                aexp.head_planes[(size_t)L * NH + h] = exp_hp;
            }
            ModelHeadReport *qrep = mc.enabled ? lp_model_cal_evaluate(&mc, "qk", L, (int)h, hits, nh, nhits, nneg, &cal) : NULL;
            if ((do_ingest || export_path || qrep) && (nh || nneg)) {
                Ref ftrajs[4];
                size_t nf = (do_ingest && !head_is_pruned(qrep)) ? build_orthonormal_factor_trajectories(Wq + h * HD * D, HD, D, Enorm, NA, &mc, ftrajs, 4u) : 0u;
                AssimPlane *ep = export_path ? &aexp.planes[exp_hp] : NULL;
                Ref r = record_circuit_polarity(mfp, &mc, qrep, "qk", L, (int)h, hits, nh, nhits, nneg, &cal, ftrajs, nf, ep);
                if (do_ingest && r.tier) crecs[ncrecs++] = r;
            }

            lp_model_cols(Vv, NA, NKV * HD, kv * HD, HD, Ah); lp_model_cols(Wo, D, QDIM, h * HD, HD, Wo_h);
            cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans, (MKL_INT)NA, (MKL_INT)HD, (MKL_INT)D, 1.0f, Ug, (MKL_INT)D, Wo_h, (MKL_INT)HD, 0.0f, Mh, (MKL_INT)HD);
            t = now();
            nh = rowsig_calibrated(Ah, NA, Mh, NA, HD, 1.0f, zmin, cap, hits, hcap, &pst, nhits, &nneg, &nst, &cal);
            dt = now() - t;
            so += dt; fo += pst.flops + nst.flops; a4o += pst.above[1] + nst.above[1];
            snprintf(cname, sizeof cname, "L%d.H%zu.ov", L, h);
            if (L == 0 && h < 2) { report(cname, &pst, &nst, &cal, dt, hits, nh, nhits, nneg, 1, &mc); FLOPS_TOTAL -= pst.flops + nst.flops; SECS_TOTAL -= dt; }
            ModelHeadReport *orep = mc.enabled ? lp_model_cal_evaluate(&mc, "ov", L, (int)h, hits, nh, nhits, nneg, &cal) : NULL;
            if (!head_is_pruned(orep)) record_flow_candidates(flow_next, flow_z, NA, layers, L, hits, nh);
            if ((do_ingest || export_path || orep) && (nh || nneg)) {
                Ref ftrajs[4];
                size_t nf = 0u;
                if (do_ingest && !head_is_pruned(orep)) {
                    for (size_t r0 = 0; r0 < HD; r0++) for (size_t c0 = 0; c0 < D; c0++) Wo_ht[r0 * D + c0] = Wo_h[c0 * HD + r0];
                    nf = build_orthonormal_factor_trajectories(Wo_ht, HD, D, Enorm, NA, &mc, ftrajs, 4u);
                }
                AssimPlane *ep = export_path ? &aexp.planes[exp_hp] : NULL;
                Ref r = record_circuit_polarity(mfp, &mc, orep, "ov", L, (int)h, hits, nh, nhits, nneg, &cal, ftrajs, nf, ep);
                if (do_ingest && r.tier) crecs[ncrecs++] = r;
            }
            #pragma omp parallel for
            for (size_t i = 0; i < NA; i++) memcpy(Vfull + i * QDIM + h * HD, Ah + i * HD, HD * sizeof(float));
        }
        lp_model_mm_abt(Vfull, Wo, Oproj, NA, D, QDIM);
        #pragma omp parallel for
        for (size_t i = 0; i < NA * D; i++) H[i] += Oproj[i];
        FLOPS_TOTAL += fq + fo; SECS_TOTAL += sq + so;
        free(Wq); free(Wk); free(Wv); free(Wo);

        snprintf(nm, sizeof nm, "model.layers.%d.mlp.down_proj.weight", L); Tensor td = lp_model_ckpt_get(&ckpt, nm); float *Wd = lp_model_decode_f32(&td);
        snprintf(nm, sizeof nm, "model.layers.%d.post_attention_layernorm.weight", L);
        char ng_nm[256], nu_nm[256];
        snprintf(ng_nm, sizeof ng_nm, "model.layers.%d.mlp.gate_proj.weight", L);
        snprintf(nu_nm, sizeof nu_nm, "model.layers.%d.mlp.up_proj.weight", L);
        Tensor tpn, twg, twu;
        double sf = 0.0;
        memset(&pst, 0, sizeof pst); memset(&nst, 0, sizeof nst);
        if (lp_model_ckpt_find_tensor(&ckpt, nm, &tpn) && lp_model_ckpt_find_tensor(&ckpt, ng_nm, &twg) && lp_model_ckpt_find_tensor(&ckpt, nu_nm, &twu)) {
            float *g_post = lp_model_decode_f32(&tpn), *Wg = lp_model_decode_f32(&twg), *Wu = lp_model_decode_f32(&twu);
            lp_model_rmsnorm_rows(H, X, NA, D, g_post, eps); free(g_post);
            lp_model_ffn_connected(X, Wg, Wu, Wd, Q, NA, D, FF);
            #pragma omp parallel for
            for (size_t i = 0; i < NA * D; i++) H[i] += Q[i];
            t = now();
            nh = rowsig_calibrated(Q, NA, Ug, NA, D, 1.0f, zmin, cap, hits, hcap, &pst, nhits, &nneg, &nst, &cal);
            sf = now() - t;
            FLOPS_TOTAL += pst.flops + nst.flops; SECS_TOTAL += sf;
            snprintf(cname, sizeof cname, "L%d.ffn", L);
            if (L == 0) { report(cname, &pst, &nst, &cal, sf, hits, nh, nhits, nneg, 1, &mc); FLOPS_TOTAL -= pst.flops + nst.flops; SECS_TOTAL -= sf; }
            size_t exp_fp = 0;
            if (export_path) {
                snprintf(ptag, sizeof ptag, "relation:L%d.ffn", L);
                exp_fp = assim_export_plane(&aexp, LP_MOLD_PLANE_RELATION, ptag);
                aexp.ffn_planes[(size_t)L] = exp_fp;
            }
            ModelHeadReport *frep = mc.enabled ? lp_model_cal_evaluate(&mc, "ffn", L, -1, hits, nh, nhits, nneg, &cal) : NULL;
            if (!head_is_pruned(frep)) record_flow_candidates(flow_next, flow_z, NA, layers, L, hits, nh);
            if ((do_ingest || export_path || frep) && (nh || nneg)) {
                Ref ftrajs[4];
                size_t nf = (do_ingest && !head_is_pruned(frep)) ? build_orthonormal_factor_trajectories(Wu, FF, D, Enorm, NA, &mc, ftrajs, 4u) : 0u;
                AssimPlane *ep = export_path ? &aexp.planes[exp_fp] : NULL;
                Ref r = record_circuit_polarity(mfp, &mc, frep, "ffn", L, -1, hits, nh, nhits, nneg, &cal, ftrajs, nf, ep);
                if (do_ingest && r.tier) crecs[ncrecs++] = r;
            }
            free(Wg); free(Wu);
        }
        free(Wd);
        printf("  layer %-2d  projections %5.2f s | %zu heads qk %6.2f s, ov %6.2f s: per row |z|>=4 %.2f (qk) %.2f (ov) | ffn %zu %5.2f s | %.1f s\n",
               L, tproj, NH, sq, so, rq ? (double)a4q / rq : 0.0, rq ? (double)a4o / rq : 0.0, FF, sf, now() - tl);
        fflush(stdout);
    }

    Ref flow_block = { 0 };
    size_t n_flow_trajs = emit_residual_flow_trajectories(mfp, &mc, NA, layers, flow_next, &flow_block);
    if (do_ingest && flow_block.tier && ncrecs < ccap) crecs[ncrecs++] = flow_block;
    free(flow_next); free(flow_z);

    if (mc.enabled) lp_model_cal_print_matrix(&mc, n_flow_trajs);
    printf("\n== total: %.1f s wall, kernel %.1f s at %.1f GFLOP/s (%.1f TFLOP)\n",
           now() - T, SECS_TOTAL, SECS_TOTAL > 0 ? FLOPS_TOTAL / SECS_TOTAL / 1e9 : 0.0, FLOPS_TOTAL / 1e12);

    if (do_ingest) {
        double ti = now();
        Ref body = ncrecs ? lp_model_blocks_of(crecs, ncrecs) : mf.witness;
        Ref tp[2] = { said_metadata(mf.witness), body };
        mf.trunk = compose(tp, 2, ref_above(tp, 2));
        mf.file = mf.trunk; mf.has_file = 1;
        Fold *fold = fold_new(); fold_events(fold, &mf, 1);
        LoadStats ls = { 0 };
        LoadWitness lw = { .id = mf.trunk.id, .trust = mf.trust };
        int rc_ = load(conninfo, 2, &mf, 1, &ls); fold_free(fold);
        if (rc_ || load_register(conninfo, 2, &lw, 1, &mf, 1) || merge(conninfo, 2, &ls)) {
            free(crecs); free(mf.ev.e);
            lp_model_cal_free(&mc);
            assim_export_free(&aexp);
            lp_model_ckpt_close(&ckpt);
            for (size_t i = 0; i < NV; i++) free(V[i].text);
            free(V); V = NULL; NV = 0;
            lp_text_free(tx);
            return 1;
        }
        char wid[33]; lp_id_hex(&mf.trunk.id, wid);
        printf("ingested witness %s (%s, trust %.2f): %zu claims attested, %llu entities new, raw_weight_bytes_retained = 0   (%.2f s)\n",
               wid, wname, mf.trust, mf.ev.n, (unsigned long long)ls.ent_rows, now() - ti);
        free(crecs); free(mf.ev.e);
    }

    int export_rc = 0;
    if (export_path) {
        const char **tok_strs = calloc(NV, sizeof(char *));
        lp_id *tok_ids = calloc(NV, sizeof(lp_id));
        for (size_t i = 0; i < NV; i++) {
            tok_strs[i] = V[i].text ? V[i].text : "<unk>";
            tok_ids[i] = V[i].id;
        }
        size_t max_pe = 1u;
        for (size_t p = 0; p < aexp.n_planes; p++) if (aexp.planes[p].n > max_pe) max_pe = aexp.planes[p].n;
        const char **ew = malloc(sizeof(char *) * max_pe);
        for (size_t i = 0; i < max_pe; i++) ew[i] = wname;

        LpMoldPlane *mplanes = calloc(aexp.n_planes ? aexp.n_planes : 1u, sizeof(LpMoldPlane));
        for (size_t p = 0; p < aexp.n_planes; p++) {
            mplanes[p].kind = aexp.planes[p].kind;
            mplanes[p].tag = aexp.planes[p].tag;
            mplanes[p].n_edges = aexp.planes[p].n;
            mplanes[p].rows = aexp.planes[p].rows;
            mplanes[p].cols = aexp.planes[p].cols;
            mplanes[p].weights = aexp.planes[p].weights;
            mplanes[p].witnesses = ew;
            mplanes[p].lineages = ew;
        }
        LpMoldLayerSpec *lspecs = calloc(n_exp_layers, sizeof(LpMoldLayerSpec));
        for (size_t L = 0; L < n_exp_layers; L++) {
            lspecs[L].n_heads = NH;
            lspecs[L].n_kv_heads = NKV;
            lspecs[L].head_planes = aexp.head_planes + L * NH;
            lspecs[L].ffn_plane = aexp.ffn_planes[L];
        }
        size_t el = strlen(export_path);
        int fmt = (el > 12u && !strcasecmp(export_path + el - 12u, ".safetensors")) ? 1 : 0;
        LpMoldSpec sp = {
            .name = wname, .out_path = export_path, .n_vocab = NV,
            .tokens = tok_strs, .token_ids = tok_ids,
            .bos_id = 0, .eos_id = NV > 1 ? 1 : 0,
            .hidden_dim = D, .n_layers = n_exp_layers, .n_heads = NH, .n_kv_heads = NKV, .ffn_dim = FF,
            .rms_eps = eps, .rope_base = rope, .f16_weights = 0, .format = fmt,
            .n_planes = aexp.n_planes, .planes = mplanes, .layer_specs = lspecs, .lm_head_plane = aexp.lm_plane
        };
        export_rc = lp_mold_export(&sp);
        free(lspecs); free(mplanes); free((void *)ew);
        free(tok_ids); free((void *)tok_strs);
    }

    lp_model_cal_free(&mc);
    assim_export_free(&aexp);
    lp_model_ckpt_close(&ckpt);
    for (size_t i = 0; i < NV; i++) free(V[i].text);
    free(V); V = NULL; NV = 0; nsample = 0;
    lp_text_free(tx);
    free(Q); free(K); free(Vv); free(Ah); free(Bh); free(Mh); free(Wo_h); free(Wo_ht); free(Vfull); free(Oproj);
    free(hits); free(nhits); free(X); free(Enorm); free(H); free(Ug); free(E); free(U); free(gf);
    return export_rc;
}
