/* CPU Mold-a-Model Analytic Per-Layer/Per-Head Operator Compiler & GGUF/SafeTensors Exporter (Export.md §25.2-25.7). */
#include "mold_internal.h"
#include "gguf_writer.h"
#include "safetensors_writer.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mkl.h>
#include <mkl_lapacke.h>

void rows_rmsnorm_f32(const float *x, float *y, size_t n, size_t d, double eps){
    for (size_t i = 0; i < n; i++) {
        double ss = 0.0;
        for (size_t c = 0; c < d; c++) ss += (double)x[i * d + c] * x[i * d + c];
        double inv = 1.0 / sqrt(ss / (double)d + eps);
        for (size_t c = 0; c < d; c++) y[i * d + c] = (float)(x[i * d + c] * inv);
    }
}

void apply_llama_rope_f32(float *vec, size_t n_heads, size_t hd, size_t pos, double rope_base){
    if (pos == 0 || hd < 2u) return;
    for (size_t h = 0; h < n_heads; h++) {
        float *v = vec + h * hd;
        for (size_t j = 0; j + 1u < hd; j += 2u) {
            double theta = (double)pos * pow(rope_base, -(double)j / (double)hd);
            double c = cos(theta), s = sin(theta);
            double x0 = (double)v[j], x1 = (double)v[j + 1u];
            v[j]      = (float)(x0 * c - x1 * s);
            v[j + 1u] = (float)(x0 * s + x1 * c);
        }
    }
}

typedef struct {
    size_t toks[MOLD_CHAIN_HORIZON + 1];
    size_t len;
    int    ends_in_eos;
} CausalChain;

size_t lp_mold_build_causal_chains(const CompactPlane *lm_plane, size_t n, size_t bos_id, size_t eos_id,
                                  CausalChain **chains_out, size_t *total_extra_states){
    *chains_out = NULL;
    *total_extra_states = 0;
    if (!lm_plane || lm_plane->ne == 0) return 0;

    int *best_next = malloc(sizeof(int) * n);
    double *best_w = calloc(n, sizeof(double));
    uint8_t *has_eos_edge = calloc(n, 1u);
    for (size_t i = 0; i < n; i++) best_next[i] = -1;

    for (size_t e = 0; e < lm_plane->ne; e++) {
        int r = lm_plane->ed[e].r, c = lm_plane->ed[e].c;
        double w = lm_plane->ed[e].w;
        if (r < 0 || (size_t)r >= n || c < 0 || (size_t)c >= n || !(w > 0.0) || r == c) continue;
        if ((size_t)c == eos_id) {
            has_eos_edge[r] = 1;
            continue;
        }
        if ((size_t)c == bos_id) continue;
        if (w > best_w[r]) {
            best_w[r] = w;
            best_next[r] = c;
        }
    }

    size_t max_extra = n * 2u;
    if (max_extra < 32u) max_extra = 32u;
    size_t cap = 64u, nc = 0, extra = 0;
    CausalChain *ch = malloc(sizeof(CausalChain) * cap);

    for (size_t start = 0; start < n && extra < max_extra; start++) {
        if (start == bos_id || start == eos_id || best_next[start] < 0) continue;
        CausalChain cur;
        memset(&cur, 0, sizeof cur);
        cur.toks[0] = bos_id;
        cur.toks[1] = start;
        cur.len = 1u;

        size_t at = start;
        while (cur.len < MOLD_CHAIN_HORIZON) {
            int nxt = best_next[at];
            if (nxt < 0) break;
            int cycle = 0;
            for (size_t q = 1u; q <= cur.len; q++) {
                if (cur.toks[q] == (size_t)nxt) { cycle = 1; break; }
            }
            if (cycle) break;
            cur.toks[++cur.len] = (size_t)nxt;
            at = (size_t)nxt;
            if (has_eos_edge[at] && best_next[at] < 0) break;
        }

        if (cur.len >= 2u) {
            size_t tail = cur.toks[cur.len];
            cur.ends_in_eos = (has_eos_edge[tail] || best_next[tail] < 0) ? 1 : 0;
            if (nc == cap) { cap *= 2u; ch = xrealloc(ch, sizeof(CausalChain) * cap); }
            ch[nc++] = cur;
            extra += (cur.len - 1u);
        }
    }

    free(best_next);
    free(best_w);
    free(has_eos_edge);
    if (nc == 0) { free(ch); return 0; }
    *chains_out = ch;
    *total_extra_states = extra;
    return nc;
}

void propagate_sequence_layer(float *H_seq, size_t seq_len, size_t D, size_t NH, size_t NKV, size_t HD, size_t FF,
                                     double eps, double rope_base,
                                     const float *wq, const float *wk, const float *wv, const float *wo,
                                     const float *fg, const float *fu, const float *fd,
                                     float *norm_buf, float *q_buf, float *k_buf, float *v_buf,
                                     float *vf_buf, float *out_buf, float *g_buf, float *u_buf){
    size_t qdim = NH * HD, kdim = NKV * HD, gqa_g = NH / NKV;
    double inv_sqrt_hd = 1.0 / sqrt((double)HD);

    rows_rmsnorm_f32(H_seq, norm_buf, seq_len, D, eps);
    cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, (MKL_INT)seq_len, (MKL_INT)qdim, (MKL_INT)D,
                1.0f, norm_buf, (MKL_INT)D, wq, (MKL_INT)D, 0.0f, q_buf, (MKL_INT)qdim);
    cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, (MKL_INT)seq_len, (MKL_INT)kdim, (MKL_INT)D,
                1.0f, norm_buf, (MKL_INT)D, wk, (MKL_INT)D, 0.0f, k_buf, (MKL_INT)kdim);
    cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, (MKL_INT)seq_len, (MKL_INT)kdim, (MKL_INT)D,
                1.0f, norm_buf, (MKL_INT)D, wv, (MKL_INT)D, 0.0f, v_buf, (MKL_INT)kdim);

    for (size_t p = 1u; p < seq_len; p++) {
        apply_llama_rope_f32(q_buf + p * qdim, NH, HD, p, rope_base);
        apply_llama_rope_f32(k_buf + p * kdim, NKV, HD, p, rope_base);
    }

    for (size_t p = 0; p < seq_len; p++) {
        const float *qp = q_buf + p * qdim;
        for (size_t h = 0; h < NH; h++) {
            size_t kv = h / gqa_g;
            const float *qh = qp + h * HD;
            double scores[MOLD_CHAIN_HORIZON + 1];
            double sm = -1e300;
            for (size_t t = 0; t <= p; t++) {
                const float *kt = k_buf + t * kdim + kv * HD;
                double s = 0.0;
                for (size_t j = 0; j < HD; j++) s += (double)qh[j] * (double)kt[j];
                s *= inv_sqrt_hd;
                scores[t] = s;
                if (s > sm) sm = s;
            }
            double esum = 0.0;
            for (size_t t = 0; t <= p; t++) {
                scores[t] = exp(scores[t] - sm);
                esum += scores[t];
            }
            float *dst = vf_buf + p * qdim + h * HD;
            for (size_t j = 0; j < HD; j++) {
                double acc = 0.0;
                for (size_t t = 0; t <= p; t++) {
                    const float *vt = v_buf + t * kdim + kv * HD;
                    acc += (scores[t] / esum) * (double)vt[j];
                }
                dst[j] = (float)acc;
            }
        }
    }

    cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, (MKL_INT)seq_len, (MKL_INT)D, (MKL_INT)qdim,
                1.0f, vf_buf, (MKL_INT)qdim, wo, (MKL_INT)qdim, 0.0f, out_buf, (MKL_INT)D);
    for (size_t i = 0; i < seq_len * D; i++) H_seq[i] += out_buf[i];

    rows_rmsnorm_f32(H_seq, norm_buf, seq_len, D, eps);
    cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, (MKL_INT)seq_len, (MKL_INT)FF, (MKL_INT)D,
                1.0f, norm_buf, (MKL_INT)D, fg, (MKL_INT)D, 0.0f, g_buf, (MKL_INT)FF);
    cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, (MKL_INT)seq_len, (MKL_INT)FF, (MKL_INT)D,
                1.0f, norm_buf, (MKL_INT)D, fu, (MKL_INT)D, 0.0f, u_buf, (MKL_INT)FF);
    for (size_t i = 0; i < seq_len * FF; i++) {
        double gv = (double)g_buf[i];
        g_buf[i] = (float)((gv / (1.0 + exp(-gv))) * (double)u_buf[i]);
    }
    cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, (MKL_INT)seq_len, (MKL_INT)D, (MKL_INT)FF,
                1.0f, g_buf, (MKL_INT)FF, fd, (MKL_INT)FF, 0.0f, out_buf, (MKL_INT)D);
    for (size_t i = 0; i < seq_len * D; i++) H_seq[i] += out_buf[i];
}

void lp_mold_synthesize_readout(const LpMoldSpec *spec, const CompactPlane *lm_plane,
                               const float *X_pos1,
                               const float *X_chain, const size_t *chain_tok, const uint8_t *chain_force_eos, size_t n_chain_states,
                               size_t n, size_t D, float *head_out){
    double delta = (spec->lm_head_max_outside_prob > 0.0 && spec->lm_head_max_outside_prob < 1.0)
        ? spec->lm_head_max_outside_prob : 1e-3;
    double floor_log = log(delta / (double)n);
    size_t safe_eos = (size_t)spec->eos_id < n ? (size_t)spec->eos_id : 0u;

    size_t *row_k = calloc(n, sizeof(size_t));
    uint8_t *is_target = calloc(n, 1);
    size_t *edge_begin = calloc(n + 1u, sizeof(size_t));
    for (size_t i = 0; i <= n; i++) edge_begin[i] = lm_plane->ne;
    for (size_t e = 0; e < lm_plane->ne; e++) {
        size_t r = (size_t)lm_plane->ed[e].r, c = (size_t)lm_plane->ed[e].c;
        if (r < n && edge_begin[r] == lm_plane->ne) edge_begin[r] = e;
        if (r < n && c < n && lm_plane->ed[e].w > 0.0) {
            row_k[r]++;
            is_target[c] = 1;
        }
    }
    for (size_t r = n; r > 0; r--) {
        if (edge_begin[r - 1u] == lm_plane->ne) edge_begin[r - 1u] = edge_begin[r];
    }

    size_t *act_tok = malloc(sizeof(size_t) * (n + n_chain_states + 1u));
    uint8_t *act_eos = calloc(n + n_chain_states + 1u, 1u);
    size_t n_pos1_act = 0;
    for (size_t i = 0; i < n; i++) {
        if (lm_plane->row_pos[i] > 0.0 || (spec->lm_head_set_mode && is_target[i])) {
            act_tok[n_pos1_act] = i;
            act_eos[n_pos1_act] = (lm_plane->row_pos[i] <= 0.0) ? 1u : 0u;
            n_pos1_act++;
        }
    }
    size_t na = n_pos1_act + n_chain_states;
    if (na == 0) {
        memcpy(head_out, X_pos1, sizeof(float) * n * D);
        free(row_k); free(is_target); free(edge_begin); free(act_tok); free(act_eos);
        return;
    }

    double *A = malloc(sizeof(double) * na * D);
    for (size_t ai = 0; ai < n_pos1_act; ai++) {
        size_t r = act_tok[ai];
        for (size_t c = 0; c < D; c++) A[ai * D + c] = (double)X_pos1[r * D + c];
    }
    for (size_t ci = 0; ci < n_chain_states; ci++) {
        size_t ai = n_pos1_act + ci;
        act_tok[ai] = chain_tok[ci];
        act_eos[ai] = chain_force_eos[ci];
        for (size_t c = 0; c < D; c++) A[ai * D + c] = (double)X_chain[ci * D + c];
    }

    size_t k = na < D ? na : D;
    double *U = malloc(sizeof(double) * na * k);
    double *S = malloc(sizeof(double) * k);
    double *Vt = malloc(sizeof(double) * k * D);
    int rc = LAPACKE_dgesdd(LAPACK_ROW_MAJOR, 'S', (lapack_int)na, (lapack_int)D,
                            A, (lapack_int)D, S, U, (lapack_int)k, Vt, (lapack_int)D);
    if (rc == 0 && S[0] > 0.0) {
        /* Softmax is strictly shift-invariant per row: subtracting each row's
         * constant floor rf sets 99.9% of entries to 0.0 while keeping exact
         * (1 - delta) probabilities at na <= D, eliminating the rank-1 floor
         * vector that otherwise dominates W_lm when na >> D.
         * Above exact interpolation (na > D), smoothly apply PMI column-centering
         * scaled by overdetermination beta = (na - D) / na so high-in-degree
         * hub targets cannot hijack unrelated prompts via the mean of A. */
        double beta = (na > D) ? ((double)(na - D) / (double)na) : 0.0;
        double *row_floors = malloc(sizeof(double) * na);
        double *u_ones = calloc(k, sizeof(double));
        double *col_sum = calloc(n, sizeof(double));
        uint32_t *col_df = calloc(n, sizeof(uint32_t));
        for (size_t ai = 0; ai < na; ai++) {
            size_t r = act_tok[ai];
            size_t kr = act_eos[ai] ? 1u : row_k[r];
            double rf = floor_log;
            if (spec->lm_head_set_mode && kr > 0 && kr < n) {
                double vk = (double)(n - kr);
                rf = -log((vk * (1.0 - delta)) / ((double)kr * delta));
            }
            row_floors[ai] = rf;
            const double *ur = U + ai * k;
            for (size_t z = 0; z < k; z++) u_ones[z] += ur[z];
        }

        double *UtT = calloc(k * n, sizeof(double));
        for (size_t ai = 0; ai < na; ai++) {
            size_t r = act_tok[ai];
            double rf = row_floors[ai];
            const double *ur = U + ai * k;
            if (act_eos[ai] || lm_plane->row_pos[r] <= 0.0) {
                double vk = (double)(n > 1u ? (n - 1u) : 1u);
                double target = spec->lm_head_set_mode ? 0.0 : (rf + log(vk * (1.0 - delta) / delta));
                double dlt = target - rf;
                if (dlt != 0.0) {
                    col_sum[safe_eos] += dlt;
                    col_df[safe_eos]++;
                    for (size_t z = 0; z < k; z++) UtT[z * n + safe_eos] += ur[z] * dlt;
                }
                continue;
            }

            size_t kr = row_k[r];
            double vk = (double)(kr < n ? (n - kr) : 1u);
            for (size_t e = edge_begin[r]; e < edge_begin[r + 1u]; e++) {
                size_t c = (size_t)lm_plane->ed[e].c;
                if ((size_t)lm_plane->ed[e].r != r || c >= n) continue;
                double w = lm_plane->ed[e].w;
                double target = rf;
                if (w > 0.0 && lm_plane->row_pos[r] > 0.0) {
                    double p_rc = w / lm_plane->row_pos[r];
                    target = spec->lm_head_set_mode ? 0.0 : (rf + log(vk * (1.0 - delta) / delta * p_rc));
                } else if (w < 0.0) {
                    target = rf - log1p(fabs(w));
                }
                double dlt = target - rf;
                if (dlt == 0.0) continue;
                col_sum[c] += dlt;
                if (dlt > 0.0) col_df[c]++;
                for (size_t z = 0; z < k; z++) UtT[z * n + c] += ur[z] * dlt;
            }
        }
        if (beta > 0.0) {
            /* Subtract PMI column mean AND symmetrically equalize column L2 norm
             * by col_df^{-beta/2} so high-in-degree hubs cannot overpower specific
             * rare targets in compressed rank-D least-squares projection. */
            double inv_na = beta / (double)na;
            double *col_scale = malloc(sizeof(double) * n);
            for (size_t j = 0; j < n; j++) {
                col_scale[j] = (col_df[j] > 1u)
                    ? pow((double)col_df[j], -0.5 * beta) : 1.0;
            }
            for (size_t z = 0; z < k; z++) {
                double uz = u_ones[z] * inv_na;
                double *row = UtT + z * n;
                for (size_t j = 0; j < n; j++) {
                    double v = row[j];
                    if (col_sum[j] != 0.0) v -= uz * col_sum[j];
                    row[j] = v * col_scale[j];
                }
            }
            free(col_scale);
        }
        free(col_df);
        free(col_sum);
        free(u_ones);
        free(row_floors);

        double reg_ratio = 1e-3 + 9e-3 * beta;
        double ridge = (S[0] * reg_ratio) * (S[0] * reg_ratio);
        double tol = S[0] * 1e-6;
        for (size_t z = 0; z < k; z++) {
            double inv = S[z] > tol ? (S[z] / (S[z] * S[z] + ridge)) : 0.0;
            for (size_t j = 0; j < n; j++) UtT[z * n + j] *= inv;
        }
        double *Wd = calloc(D * n, sizeof(double));
        cblas_dgemm(CblasRowMajor, CblasTrans, CblasNoTrans, (MKL_INT)D, (MKL_INT)n, (MKL_INT)k,
                    1.0, Vt, (MKL_INT)D, UtT, (MKL_INT)n, 0.0, Wd, (MKL_INT)n);
        for (size_t i = 0; i < n; i++) for (size_t c = 0; c < D; c++) head_out[i * D + c] = (float)Wd[c * n + i];
        free(Wd); free(UtT);
    } else {
        memcpy(head_out, X_pos1, sizeof(float) * n * D);
    }

    free(row_k); free(is_target); free(edge_begin);
    free(act_tok); free(act_eos);
    free(A); free(U); free(S); free(Vt);
}

int lp_mold_emit_tensor(lp_gguf_writer *gw, lp_st_writer *sw, const char *name,
                       const uint64_t *gguf_dims, uint32_t ndim,
                       const float *f32, int use_f16){
    size_t nel = 1u;
    for (uint32_t i = 0; i < ndim; i++) nel *= (size_t)gguf_dims[i];

    uint64_t st_dims[LP_TENSOR_MAX_DIMS];
    for (uint32_t i = 0; i < ndim; i++) st_dims[i] = gguf_dims[ndim - 1u - i];

    const void *payload = f32;
    uint16_t *f16 = NULL;
    lp_dtype dt = LP_DTYPE_F32;
    if (use_f16) {
        dt = LP_DTYPE_F16;
        f16 = malloc(sizeof(uint16_t) * nel);
        for (size_t i = 0; i < nel; i++) f16[i] = lp_f32_to_f16(f32[i]);
        payload = f16;
    }

    int rc = 0;
    if (gw) rc = lp_gguf_writer_add_tensor(gw, name, dt, gguf_dims, ndim, payload);
    else if (sw) rc = lp_st_writer_add_tensor(sw, name, dt, st_dims, ndim, payload);
    else rc = -1;

    free(f16);
    return rc;
}

void lp_mold_compile_layer_per_head(size_t L, size_t NL, size_t n, size_t D, size_t NH, size_t NKV, size_t HD, size_t FF,
                                   size_t eos_id, double fw_lambda, const double *Xd,
                                   const CompactPlane *planes, size_t n_planes,
                                   const size_t *head_planes, size_t ffn_plane,
                                   float *wq, float *wk, float *wv, float *wo,
                                   float *fg, float *fu, float *fd){
    size_t qdim = NH * HD, kdim = NKV * HD;
    double depth_gain = 1.0 / sqrt((double)NL);
    double inv_n = 1.0 / (double)n;

    memset(wq, 0, sizeof(float) * qdim * D);
    memset(wk, 0, sizeof(float) * kdim * D);
    memset(wv, 0, sizeof(float) * kdim * D);
    memset(wo, 0, sizeof(float) * D * qdim);

    double *MX = malloc(sizeof(double) * n * D);
    double *MX_step = malloc(sizeof(double) * n * D);
    double *TMX = malloc(sizeof(double) * n * D);
    double *B = malloc(sizeof(double) * D * D);
    double *T = malloc(sizeof(double) * D * D);
    double *UB = malloc(sizeof(double) * D * D), *SB = malloc(sizeof(double) * D), *VtB = malloc(sizeof(double) * D * D);
    double *UT = malloc(sizeof(double) * D * D), *ST = malloc(sizeof(double) * D), *VtT = malloc(sizeof(double) * D * D);

    double *wk_acc = calloc(kdim * D, sizeof(double));
    double *wv_acc = calloc(kdim * D, sizeof(double));
    size_t group = NH / NKV;
    double inv_g = 1.0 / (double)group;

    size_t *plane_occ = calloc(n_planes ? n_planes : 1u, sizeof(size_t));

    double mean_pw = 0.0;
    for (size_t h = 0; h < NH; h++) {
        size_t pi = head_planes ? (head_planes[h] % n_planes) : (h % n_planes);
        double pw = planes[pi].plane_weight > 0.0 ? planes[pi].plane_weight : 1.0;
        mean_pw += pw;
    }
    mean_pw = NH ? (mean_pw / (double)NH) : 1.0;
    if (!(mean_pw > 0.0)) mean_pw = 1.0;

    for (size_t h = 0; h < NH; h++) {
        size_t pi = head_planes ? (head_planes[h] % n_planes) : (h % n_planes);
        size_t occ_idx = plane_occ[pi]++;
        const CompactPlane *pl = &planes[pi];
        double pw_rel = (pl->plane_weight > 0.0 ? pl->plane_weight : 1.0) / mean_pw;
        double head_gain = sqrt(pw_rel);
        double qk_gain = sqrt(head_gain);

        lp_mold_sparse_apply_plane(pl, eos_id, Xd, MX, n, D);
        if (L > 0 && (pl->kind == LP_MOLD_PLANE_TRAJECTORY || pl->kind == LP_MOLD_PLANE_RELATION)) {
            size_t extra_steps = L < 3u ? L : 3u;
            double acc_w = 1.0;
            for (size_t st = 0; st < extra_steps; st++) {
                lp_mold_sparse_apply_plane(pl, eos_id, MX, MX_step, n, D);
                double w_prev, w_cur;
                if (fw_lambda > 0.0 && fw_lambda < 0.9) {
                    double hop_gamma = pow(1.0 - fw_lambda, (double)(st + 1u));
                    w_cur = hop_gamma / (acc_w + hop_gamma);
                    w_prev = 1.0 - w_cur;
                    acc_w += hop_gamma;
                } else {
                    w_prev = (double)(st + 1u) / (double)(st + 2u);
                    w_cur = 1.0 - w_prev;
                }
                for (size_t i = 0; i < n * D; i++) MX[i] = w_prev * MX[i] + w_cur * MX_step[i];
            }
        }

        cblas_dgemm(CblasRowMajor, CblasTrans, CblasNoTrans,
                    (MKL_INT)D, (MKL_INT)D, (MKL_INT)n,
                    inv_n, Xd, (MKL_INT)D, MX, (MKL_INT)D, 0.0, B, (MKL_INT)D);

        for (size_t i = 0; i < n * D; i++) TMX[i] = MX[i] - Xd[i];
        cblas_dgemm(CblasRowMajor, CblasTrans, CblasNoTrans,
                    (MKL_INT)D, (MKL_INT)D, (MKL_INT)n,
                    inv_n, Xd, (MKL_INT)D, TMX, (MKL_INT)D, 0.0, T, (MKL_INT)D);

        int rcB = LAPACKE_dgesdd(LAPACK_ROW_MAJOR, 'A', (lapack_int)D, (lapack_int)D, B, (lapack_int)D, SB, UB, (lapack_int)D, VtB, (lapack_int)D);
        int rcT = LAPACKE_dgesdd(LAPACK_ROW_MAJOR, 'A', (lapack_int)D, (lapack_int)D, T, (lapack_int)D, ST, UT, (lapack_int)D, VtT, (lapack_int)D);
        double sB_norm = (rcB == 0 && SB[0] > 1.0) ? SB[0] : 1.0;
        double sT_norm = (rcT == 0 && ST[0] > 1.0) ? ST[0] : 1.0;

        size_t kv = h / group;
        size_t mode_base = (occ_idx * HD) % D;

        for (size_t j = 0; j < HD; j++) {
            size_t qrow = h * HD + j;
            size_t krow = kv * HD + j;
            size_t mode = (mode_base + j) % D;
            if (rcB == 0 && SB[mode] > 0.0) {
                double sgn = sqrt(SB[mode] / sB_norm) * depth_gain * qk_gain;
                for (size_t c = 0; c < D; c++) {
                    wq[qrow * D + c] = (float)(sgn * UB[c * D + mode]);
                    wk_acc[krow * D + c] += sgn * VtB[mode * D + c] * inv_g;
                }
            }
            if (rcT == 0 && ST[mode] > 0.0) {
                double sgn = sqrt(ST[mode] / sT_norm) * 0.5 * depth_gain * head_gain / sqrt((double)NH);
                for (size_t c = 0; c < D; c++) {
                    wv_acc[krow * D + c] += sgn * UT[c * D + mode] * inv_g;
                    wo[c * qdim + qrow] = (float)(sgn * VtT[mode * D + c]);
                }
            }
        }
    }
    for (size_t i = 0; i < kdim * D; i++) {
        wk[i] = (float)wk_acc[i];
        wv[i] = (float)wv_acc[i];
    }

    const CompactPlane *fpl = &planes[ffn_plane % n_planes];
    double ffn_pw = sqrt((fpl->plane_weight > 0.0 ? fpl->plane_weight : 1.0) / mean_pw);
    if (ffn_pw < 0.5) ffn_pw = 0.5;
    if (ffn_pw > 2.0) ffn_pw = 2.0;
    lp_mold_sparse_apply_plane(fpl, eos_id, Xd, MX, n, D);
    cblas_dgemm(CblasRowMajor, CblasTrans, CblasNoTrans,
                (MKL_INT)D, (MKL_INT)D, (MKL_INT)n,
                inv_n, Xd, (MKL_INT)D, MX, (MKL_INT)D, 0.0, B, (MKL_INT)D);
    for (size_t i = 0; i < n * D; i++) TMX[i] = MX[i] - Xd[i];
    cblas_dgemm(CblasRowMajor, CblasTrans, CblasNoTrans,
                (MKL_INT)D, (MKL_INT)D, (MKL_INT)n,
                inv_n, Xd, (MKL_INT)D, TMX, (MKL_INT)D, 0.0, T, (MKL_INT)D);

    int rcFB = LAPACKE_dgesdd(LAPACK_ROW_MAJOR, 'A', (lapack_int)D, (lapack_int)D, B, (lapack_int)D, SB, UB, (lapack_int)D, VtB, (lapack_int)D);
    int rcFR = LAPACKE_dgesdd(LAPACK_ROW_MAJOR, 'A', (lapack_int)D, (lapack_int)D, T, (lapack_int)D, ST, UT, (lapack_int)D, VtT, (lapack_int)D);

    memset(fg, 0, sizeof(float) * FF * D);
    memset(fu, 0, sizeof(float) * FF * D);
    memset(fd, 0, sizeof(float) * D * FF);
    if (rcFR == 0 && rcFB == 0) {
        double sFB_norm = SB[0] > 1.0 ? SB[0] : 1.0;
        double sFR_norm = ST[0] > 1.0 ? ST[0] : 1.0;
        double ffn_norm = 0.5 * depth_gain * ffn_pw / sqrt((double)(FF / D ? (FF / D) : 1u));
        for (size_t z = 0; z < FF; z++) {
            size_t mode = z % D;
            size_t harmonic_band = z / D;
            double phase_sign = (harmonic_band & 1u) ? -1.0 : 1.0;
            double band_scale = 1.0 / (double)(1u + harmonic_band);
            double sf = (ST[mode] > 0.0 ? sqrt(ST[mode] / sFR_norm) : 0.0) * ffn_norm * band_scale;
            double sg = (SB[mode] > 0.0 ? sqrt(SB[mode] / sFB_norm) : 1.0) * band_scale * phase_sign;
            size_t rot_mode = (mode + L) % D;
            for (size_t c = 0; c < D; c++) {
                fu[z * D + c] = (float)(sf * UT[c * D + mode]);
                fd[c * FF + z] = (float)(sf * VtT[mode * D + c]);
                fg[z * D + c] = (float)(sg * UB[c * D + rot_mode]);
            }
        }
    }

    free(plane_occ);
    free(wk_acc); free(wv_acc);
    free(MX); free(MX_step); free(TMX);
    free(B); free(T);
    free(UB); free(SB); free(VtB);
    free(UT); free(ST); free(VtT);
}

