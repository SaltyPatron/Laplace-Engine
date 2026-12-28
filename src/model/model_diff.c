/* Cross-Model & Substrate Orthogonal Procrustes Alignment (`laplace model diff`, lp_procrustes, det R = +1). */
#include "model_internal.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mkl.h>
#include <mkl_lapacke.h>

typedef struct {
    lp_id   *ids;
    char   **texts;
    double  *vecs;
    size_t   n;
    size_t   dim;
} DiffState;

static void diff_state_free(DiffState *s){
    if (!s) return;
    if (s->texts) for (size_t i = 0; i < s->n; i++) free(s->texts[i]);
    free(s->texts);
    free(s->ids);
    free(s->vecs);
    memset(s, 0, sizeof *s);
}

static int is_substrate_spec(const char *spec){
    if (!spec || !*spec) return 0;
    if (os_exists(spec)) return 0;
    return !strcmp(spec, "substrate") || !strcmp(spec, "db") || !strncmp(spec, "witness:", 8);
}

static int load_ckpt_diff_state(const char *path, lp_text *tx, int layers, DiffState *out){
    memset(out, 0, sizeof *out);
    Ckpt ckpt;
    if (lp_model_ckpt_open_checked(path, &ckpt) != 0) return -1;

    size_t D = 0, NH = 0, NKV = 0, NL = 0, FF = 0, HD = 0; double eps, rope;
    if (lp_model_read_ckpt_geometry(&ckpt, path, &D, &NH, &NKV, &NL, &FF, &HD, &eps, &rope) != 0) {
        fprintf(stderr, "%s: missing model geometry\n", path);
        lp_model_ckpt_close(&ckpt);
        return -1;
    }
    size_t QDIM = NH * HD;
    int run_layers = layers < 0 ? (int)NL : (layers > (int)NL ? (int)NL : layers);

    size_t nv = 0;
    Tok *voc = lp_model_load_vocab(&ckpt, ckpt.dir, tx, 0, &nv, NULL);
    Tensor te;
    if (!lp_model_ckpt_find_tensor(&ckpt, "model.embed_tokens.weight", &te)) {
        fprintf(stderr, "%s: missing embedding tensor\n", path);
        for (size_t i = 0; i < nv; i++) free(voc[i].text);
        free(voc);
        lp_model_ckpt_close(&ckpt);
        return -1;
    }
    size_t NT = te.shape[0];
    float *H = lp_model_decode_f32(&te);

    if (run_layers > 0) {
        float *X = malloc(sizeof(float) * NT * D);
        float *Q = malloc(sizeof(float) * NT * (QDIM > FF ? QDIM : FF));
        float *Vv = malloc(sizeof(float) * NT * NKV * HD);
        float *Vfull = malloc(sizeof(float) * NT * QDIM);
        float *Oproj = malloc(sizeof(float) * NT * D);
        for (int L = 0; L < run_layers; L++) {
            char nm[256], ng_nm[256], nu_nm[256];
            Tensor tg, tv, to, td, tpn, twg, twu;
            snprintf(nm, sizeof nm, "model.layers.%d.input_layernorm.weight", L);
            if (!lp_model_ckpt_find_tensor(&ckpt, nm, &tg)) break;
            snprintf(nm, sizeof nm, "model.layers.%d.self_attn.v_proj.weight", L);
            if (!lp_model_ckpt_find_tensor(&ckpt, nm, &tv)) break;
            snprintf(nm, sizeof nm, "model.layers.%d.self_attn.o_proj.weight", L);
            if (!lp_model_ckpt_find_tensor(&ckpt, nm, &to)) break;
            float *g = lp_model_decode_f32(&tg), *Wv = lp_model_decode_f32(&tv), *Wo = lp_model_decode_f32(&to);
            lp_model_rmsnorm_rows(H, X, NT, D, g, eps);
            lp_model_mm_abt(X, Wv, Vv, NT, NKV * HD, D);
            for (size_t h = 0; h < NH; h++) {
                size_t kv = h / (NH / NKV);
                #pragma omp parallel for
                for (size_t i = 0; i < NT; i++)
                    memcpy(Vfull + i * QDIM + h * HD, Vv + i * (NKV * HD) + kv * HD, HD * sizeof(float));
            }
            lp_model_mm_abt(Vfull, Wo, Oproj, NT, D, QDIM);
            #pragma omp parallel for
            for (size_t i = 0; i < NT * D; i++) H[i] += Oproj[i];
            free(g); free(Wv); free(Wo);

            snprintf(nm, sizeof nm, "model.layers.%d.mlp.down_proj.weight", L);
            snprintf(ng_nm, sizeof ng_nm, "model.layers.%d.mlp.gate_proj.weight", L);
            snprintf(nu_nm, sizeof nu_nm, "model.layers.%d.mlp.up_proj.weight", L);
            char pn_nm[256];
            snprintf(pn_nm, sizeof pn_nm, "model.layers.%d.post_attention_layernorm.weight", L);
            if (lp_model_ckpt_find_tensor(&ckpt, pn_nm, &tpn) && lp_model_ckpt_find_tensor(&ckpt, ng_nm, &twg) &&
                lp_model_ckpt_find_tensor(&ckpt, nu_nm, &twu) && lp_model_ckpt_find_tensor(&ckpt, nm, &td)) {
                float *gp = lp_model_decode_f32(&tpn), *Wg = lp_model_decode_f32(&twg), *Wu = lp_model_decode_f32(&twu), *Wd = lp_model_decode_f32(&td);
                lp_model_rmsnorm_rows(H, X, NT, D, gp, eps);
                lp_model_ffn_connected(X, Wg, Wu, Wd, Q, NT, D, FF);
                #pragma omp parallel for
                for (size_t i = 0; i < NT * D; i++) H[i] += Q[i];
                free(gp); free(Wg); free(Wu); free(Wd);
            }
        }
        free(X); free(Q); free(Vv); free(Vfull); free(Oproj);

        Tensor tn;
        if (lp_model_ckpt_find_tensor(&ckpt, "model.norm.weight", &tn)) {
            float *gf = lp_model_decode_f32(&tn);
            float *Hn = malloc(sizeof(float) * NT * D);
            lp_model_rmsnorm_rows(H, Hn, NT, D, gf, eps);
            free(gf); free(H); H = Hn;
        }
    }

    size_t limit_v = nv < NT ? nv : NT;
    lp_idmap *umap = lp_idmap_sized(sizeof(size_t));
    size_t *counts = calloc(limit_v ? limit_v : 1u, sizeof(size_t));
    out->ids = malloc(sizeof(lp_id) * (limit_v ? limit_v : 1u));
    out->texts = calloc(limit_v ? limit_v : 1u, sizeof(char *));
    out->vecs = calloc((limit_v ? limit_v : 1u) * D, sizeof(double));
    out->dim = D;

    for (size_t i = 0; i < limit_v; i++) {
        if (!voc[i].text || voc[i].kind != 0) continue;
        bool fresh = false;
        size_t *slot = lp_idmap_get(umap, &voc[i].id, &fresh);
        size_t idx = 0;
        if (fresh) {
            idx = out->n++;
            *slot = idx;
            out->ids[idx] = voc[i].id;
            out->texts[idx] = strdup(voc[i].text);
        } else {
            idx = *slot;
        }
        counts[idx]++;
        const float *hr = H + i * D;
        double *dst = out->vecs + idx * D;
        for (size_t k = 0; k < D; k++) dst[k] += (double)hr[k];
    }
    for (size_t u = 0; u < out->n; u++) {
        if (counts[u] > 1u) {
            double inv = 1.0 / (double)counts[u];
            for (size_t k = 0; k < D; k++) out->vecs[u * D + k] *= inv;
        }
    }

    free(counts);
    lp_idmap_free(umap);
    free(H);
    for (size_t i = 0; i < nv; i++) free(voc[i].text);
    free(voc);
    lp_model_ckpt_close(&ckpt);
    return out->n > 0 ? 0 : -1;
}

static size_t collect_witness_claims(PGconn *pg, const lp_id *trunk, lp_id **out_ids){
    *out_ids = NULL;
    lp_idmap *seen = lp_idmap_new();
    lp_idmap *claims = lp_idmap_new();
    Ids frontier = { 0 };
    lp_idmap_put(seen, trunk, NULL);
    lp_push(&frontier, *trunk);

    while (frontier.n > 0 && lp_idmap_count(seen) < 65536u) {
        Ids next = { 0 };
        for (size_t o = 0; o < frontier.n; o += DB_ID_WINDOW) {
            size_t chunk = frontier.n - o < DB_ID_WINDOW ? frontier.n - o : DB_ID_WINDOW;
            Args a = { 0 };
            arg_ids(&a, frontier.v + o, chunk);
            PGresult *q = db_call_try(pg, LP_SQL_PHYSICALITY_BATCH, &a, NULL, 0);
            args_free(&a);
            if (!q) continue;
            int nr = PQntuples(q);
            for (int r = 0; r < nr; r++) {
                const lp_id *eid = col_id(q, r, 0);
                uint64_t mask = (uint64_t)col_i64(q, r, 2);
                if (mask & (UINT64_C(1) << LP_KIND_CLAIM)) {
                    lp_idmap_put(claims, eid, NULL);
                    continue;
                }
                lp_path p = col_path(q, r, 1);
                for (size_t v = 0; v < p.n; v++) {
                    lp_id cid = lp_path_id(p, v);
                    if (lp_tier0_codepoint(T0, &cid) >= 0) continue;
                    bool fresh = false;
                    lp_idmap_put(seen, &cid, &fresh);
                    if (fresh && lp_idmap_count(seen) < 65536u) lp_push(&next, cid);
                }
            }
            PQclear(q);
        }
        lp_vec_free(&frontier);
        frontier = next;
    }
    lp_vec_free(&frontier);
    lp_idmap_free(seen);

    size_t nc = lp_idmap_count(claims);
    if (nc > 0) {
        *out_ids = malloc(sizeof(lp_id) * nc);
        memcpy(*out_ids, lp_idmap_keys(claims), sizeof(lp_id) * nc);
    }
    lp_idmap_free(claims);
    return nc;
}

static int resolve_witness_trunk(PGconn *pg, const char *wspec, lp_id *out_id){
    if (strlen(wspec) == 32u && lp_id_unhex(wspec, out_id)) return 0;
    Args a = { 0 };
    PGresult *q = db_call_try(pg, LP_SQL_WITNESSES_NAMED, &a, NULL, 0);
    args_free(&a);
    if (!q) return -1;
    int found = -1;
    for (int r = 0; r < PQntuples(q); r++) {
        const char *nm = col_str(q, r, 4);
        if (nm && !strcmp(nm, wspec)) {
            *out_id = *col_id(q, r, 0);
            found = 0;
            break;
        }
    }
    PQclear(q);
    return found;
}

static int load_substrate_diff_state(const char *spec, const char *conninfo,
                                     const lp_id *hint_ids, char *const *hint_texts, size_t n_hint,
                                     DiffState *out){
    memset(out, 0, sizeof *out);
    PGconn *pg = db_try(conninfo ? conninfo : laplace_db());
    if (!pg) {
        fprintf(stderr, "laplace model diff: cannot connect to PostgreSQL substrate (%s)\n",
                conninfo ? conninfo : laplace_db());
        return -1;
    }

    int scoped = 0;
    lp_id wit_id = { { 0 } };
    if (!strncmp(spec, "witness:", 8)) {
        if (resolve_witness_trunk(pg, spec + 8, &wit_id) != 0) {
            fprintf(stderr, "laplace model diff: witness '%s' not found in substrate\n", spec + 8);
            PQfinish(pg);
            return -1;
        }
        scoped = 1;
    }

    lp_id *cand_ids = NULL;
    size_t ncand = 0;
    if (hint_ids && n_hint > 0) {
        cand_ids = malloc(sizeof(lp_id) * n_hint);
        memcpy(cand_ids, hint_ids, sizeof(lp_id) * n_hint);
        ncand = n_hint;
    } else if (scoped) {
        ncand = collect_witness_claims(pg, &wit_id, &cand_ids);
    }
    if (!ncand) {
        free(cand_ids);
        PQfinish(pg);
        return -1;
    }

    double *c4 = calloc(ncand * 4u, sizeof(double));
    uint8_t *has_c = calloc(ncand, 1u);
    coords_of(pg, cand_ids, (int)ncand, c4, has_c);

    lp_rating *rats = NULL;
    int64_t *matches = NULL;
    uint8_t *has_s = NULL;
    size_t dim = scoped ? 6u : 4u;
    if (scoped) {
        rats = calloc(ncand, sizeof(lp_rating));
        matches = calloc(ncand, sizeof(int64_t));
        has_s = calloc(ncand, 1u);
        standings_of_ids(pg, cand_ids, (int)ncand, &wit_id, 1, 1, rats, matches, has_s);
    }

    Reader *rd = hint_texts ? NULL : reader_new(pg);
    if (rd && ncand > 0) reader_prefetch(rd, cand_ids, ncand, 128);

    out->ids = malloc(sizeof(lp_id) * ncand);
    out->texts = calloc(ncand, sizeof(char *));
    out->vecs = calloc(ncand * dim, sizeof(double));
    out->dim = dim;

    for (size_t i = 0; i < ncand; i++) {
        if (!has_c[i]) continue;
        if (scoped && !has_s[i] && hint_ids == NULL) continue;
        size_t u = out->n++;
        out->ids[u] = cand_ids[i];
        if (hint_texts && hint_texts[i]) out->texts[u] = strdup(hint_texts[i]);
        else if (rd) out->texts[u] = reader_text(rd, &cand_ids[i], 128);
        if (!out->texts[u]) { out->texts[u] = malloc(33); lp_id_hex(&cand_ids[i], out->texts[u]); }
        for (size_t d = 0; d < 4u; d++) out->vecs[u * dim + d] = c4[i * 4u + d];
        if (scoped) {
            double mu = has_s[i] ? (rats[i].rating - LP_GLICKO_RATING) / LP_GLICKO_SCALE : 0.0;
            double cert = has_s[i] ? (LP_GLICKO_DEVIATION - rats[i].deviation) / LP_GLICKO_DEVIATION : 0.0;
            out->vecs[u * dim + 4u] = mu;
            out->vecs[u * dim + 5u] = cert;
        }
    }

    if (rd) reader_free(rd);
    free(rats); free(matches); free(has_s);
    free(c4); free(has_c); free(cand_ids);
    PQfinish(pg);
    return out->n > 0 ? 0 : -1;
}

static void project_centered_subspace(const double *X, size_t n, size_t D, size_t d, double *out_nd){
    double *Xc = malloc(sizeof(double) * n * D);
    for (size_t c = 0; c < D; c++) {
        double mean = 0.0;
        for (size_t i = 0; i < n; i++) mean += X[i * D + c];
        mean /= (double)n;
        for (size_t i = 0; i < n; i++) Xc[i * D + c] = X[i * D + c] - mean;
    }
    if (D == d) {
        memcpy(out_nd, Xc, sizeof(double) * n * d);
        free(Xc);
        return;
    }

    double *C = calloc(D * D, sizeof(double));
    double *ev = malloc(sizeof(double) * D);
    cblas_dgemm(CblasRowMajor, CblasTrans, CblasNoTrans, (MKL_INT)D, (MKL_INT)D, (MKL_INT)n,
                1.0 / (double)n, Xc, (MKL_INT)D, Xc, (MKL_INT)D, 0.0, C, (MKL_INT)D);
    int rc = LAPACKE_dsyevd(LAPACK_ROW_MAJOR, 'V', 'U', (lapack_int)D, C, (lapack_int)D, ev);
    double *basis = calloc(d * D, sizeof(double));
    if (rc == 0) {
        for (size_t k = 0; k < d; k++) {
            size_t col = D - 1u - k;
            for (size_t j = 0; j < D; j++) basis[k * D + j] = C[j * D + col];
        }
    } else {
        for (size_t k = 0; k < d; k++) basis[k * D + k] = 1.0;
    }
    (void)lp_model_orthonormalize_factor_basis(basis, d, D);
    cblas_dgemm(CblasRowMajor, CblasNoTrans, CblasTrans, (MKL_INT)n, (MKL_INT)d, (MKL_INT)D,
                1.0, Xc, (MKL_INT)D, basis, (MKL_INT)D, 0.0, out_nd, (MKL_INT)d);

    for (size_t c = 0; c < d; c++) {
        double mean = 0.0;
        for (size_t i = 0; i < n; i++) mean += out_nd[i * d + c];
        mean /= (double)n;
        for (size_t i = 0; i < n; i++) out_nd[i * d + c] -= mean;
    }
    free(basis); free(ev); free(C); free(Xc);
}

typedef struct { lp_id id; size_t idx_a, idx_b; } SharedAnchor;
static int cmp_shared_anchor(const void *a, const void *b){
    return lp_id_cmp(&((const SharedAnchor *)a)->id, &((const SharedAnchor *)b)->id);
}
static int cmp_diff_entry_desc(const void *a, const void *b){
    const LpModelDiffEntry *x = a, *y = b;
    if (x->residual != y->residual) return x->residual > y->residual ? -1 : 1;
    return lp_id_cmp(&x->id, &y->id);
}

int lp_model_diff(const char *src_a, const char *src_b, const char *conninfo,
                  int layers, size_t max_dim, LpModelDiffReport *out){
    if (!src_a || !src_b || !out) return -1;
    memset(out, 0, sizeof *out);
    if (!lp_mkl_reproducible()) return -1;
    tier0_open(NULL);
    lp_text *tx = lp_text_new(T0);
    if (!tx) return -1;

    DiffState sa = { 0 }, sb = { 0 };
    int a_sub = is_substrate_spec(src_a), b_sub = is_substrate_spec(src_b);
    int rc = 0;
    if (!a_sub) {
        rc = load_ckpt_diff_state(src_a, tx, layers, &sa);
        if (rc == 0) {
            rc = b_sub ? load_substrate_diff_state(src_b, conninfo, sa.ids, sa.texts, sa.n, &sb)
                       : load_ckpt_diff_state(src_b, tx, layers, &sb);
        }
    } else if (!b_sub) {
        rc = load_ckpt_diff_state(src_b, tx, layers, &sb);
        if (rc == 0) rc = load_substrate_diff_state(src_a, conninfo, sb.ids, sb.texts, sb.n, &sa);
    } else {
        rc = load_substrate_diff_state(src_a, conninfo, NULL, NULL, 0, &sa);
        if (rc == 0) rc = load_substrate_diff_state(src_b, conninfo, sa.ids, sa.texts, sa.n, &sb);
    }
    lp_text_free(tx);
    if (rc != 0) { diff_state_free(&sa); diff_state_free(&sb); return -1; }

    lp_idmap *map_b = lp_idmap_sized(sizeof(size_t));
    for (size_t i = 0; i < sb.n; i++) *(size_t *)lp_idmap_get(map_b, &sb.ids[i], NULL) = i;

    SharedAnchor *sh = malloc(sizeof(SharedAnchor) * (sa.n ? sa.n : 1u));
    size_t nsh = 0;
    for (size_t i = 0; i < sa.n; i++) {
        size_t *bi = lp_idmap_lookup(map_b, &sa.ids[i]);
        if (bi) sh[nsh++] = (SharedAnchor){ sa.ids[i], i, *bi };
    }
    lp_idmap_free(map_b);

    if (nsh < 2u) {
        free(sh); diff_state_free(&sa); diff_state_free(&sb);
        return -2;
    }
    lp_sort(sh, nsh, sizeof(SharedAnchor), cmp_shared_anchor);

    size_t d = sa.dim < sb.dim ? sa.dim : sb.dim;
    if (d > nsh) d = nsh;
    if (max_dim > 0 && d > max_dim) d = max_dim;
    if (d == 0) { free(sh); diff_state_free(&sa); diff_state_free(&sb); return -2; }

    double *Ar = malloc(sizeof(double) * nsh * sa.dim);
    double *Br = malloc(sizeof(double) * nsh * sb.dim);
    for (size_t i = 0; i < nsh; i++) {
        memcpy(Ar + i * sa.dim, sa.vecs + sh[i].idx_a * sa.dim, sizeof(double) * sa.dim);
        memcpy(Br + i * sb.dim, sb.vecs + sh[i].idx_b * sb.dim, sizeof(double) * sb.dim);
    }

    double *A = malloc(sizeof(double) * nsh * d);
    double *B = malloc(sizeof(double) * nsh * d);
    project_centered_subspace(Ar, nsh, sa.dim, d, A);
    project_centered_subspace(Br, nsh, sb.dim, d, B);
    free(Ar); free(Br);

    double b_frob2 = 0.0;
    for (size_t i = 0; i < nsh * d; i++) b_frob2 += B[i] * B[i];
    if (b_frob2 > 0.0) {
        double inv_rms = sqrt((double)nsh / b_frob2);
        for (size_t i = 0; i < nsh * d; i++) B[i] *= inv_rms;
        b_frob2 = (double)nsh;
    }

    double *R = malloc(sizeof(double) * d * d);
    double scale = 1.0;
    int prc = lp_procrustes(A, B, nsh, d, R, &scale);
    if (prc != 0) {
        free(R); free(A); free(B); free(sh);
        diff_state_free(&sa); diff_state_free(&sb);
        return prc;
    }

    double *AR = malloc(sizeof(double) * nsh * d);
    cblas_dgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans, (MKL_INT)nsh, (MKL_INT)d, (MKL_INT)d,
                scale, A, (MKL_INT)d, R, (MKL_INT)d, 0.0, AR, (MKL_INT)d);

    out->n_shared = nsh;
    out->dim = d;
    out->scale = scale;
    out->entries = calloc(nsh, sizeof(LpModelDiffEntry));

    double *rvals = malloc(sizeof(double) * nsh);
    double sum_r = 0.0, sum_r2 = 0.0;
    for (size_t i = 0; i < nsh; i++) {
        double d2 = 0.0;
        for (size_t k = 0; k < d; k++) {
            double df = AR[i * d + k] - B[i * d + k];
            d2 += df * df;
        }
        double ri = sqrt(d2);
        rvals[i] = ri;
        sum_r += ri;
        sum_r2 += d2;
        out->entries[i].id = sh[i].id;
        const char *txt = sa.texts[sh[i].idx_a] ? sa.texts[sh[i].idx_a] : sb.texts[sh[i].idx_b];
        out->entries[i].text = strdup(txt ? txt : "");
        out->entries[i].residual = ri;
    }
    lp_sort(rvals, nsh, sizeof(double), lp_model_cmp_f64_asc);
    out->mean_residual = sum_r / (double)nsh;
    out->median_residual = (nsh & 1u) ? rvals[nsh / 2u] : 0.5 * (rvals[nsh / 2u - 1u] + rvals[nsh / 2u]);
    out->frobenius_rel = b_frob2 > 0.0 ? sqrt(sum_r2 / b_frob2) : 0.0;
    lp_sort(out->entries, nsh, sizeof(LpModelDiffEntry), cmp_diff_entry_desc);

    free(rvals); free(AR); free(R); free(A); free(B); free(sh);
    diff_state_free(&sa); diff_state_free(&sb);
    return 0;
}

void lp_model_diff_free(LpModelDiffReport *rep){
    if (!rep) return;
    if (rep->entries) {
        for (size_t i = 0; i < rep->n_shared; i++) free(rep->entries[i].text);
        free(rep->entries);
    }
    memset(rep, 0, sizeof *rep);
}

int lp_cmd_model_diff(int argc, char **argv){
    if (argc < 4) {
        fprintf(stderr, "usage: laplace model diff <model_or_substrate_A> <model_or_substrate_B> [-d conninfo] [--layers N] [--dim D] [--top K] [--json]\n");
        return 2;
    }
    const char *src_a = argv[2], *src_b = argv[3], *conninfo = laplace_db();
    int layers = 0, json = 0;
    size_t max_dim = 0, top_k = 20u;
    for (int a = 4; a < argc; a++) {
        if (!strcmp(argv[a], "-d") && a + 1 < argc) conninfo = argv[++a];
        else if (!strcmp(argv[a], "--layers") && a + 1 < argc) layers = atoi(argv[++a]);
        else if (!strcmp(argv[a], "--dim") && a + 1 < argc) {
            int d = atoi(argv[++a]);
            if (d <= 0) { fprintf(stderr, "laplace model diff: --dim must be positive\n"); return 2; }
            max_dim = (size_t)d;
        } else if (!strcmp(argv[a], "--top") && a + 1 < argc) {
            int k = atoi(argv[++a]);
            if (k <= 0) { fprintf(stderr, "laplace model diff: --top must be positive\n"); return 2; }
            top_k = (size_t)k;
        } else if (!strcmp(argv[a], "--json")) json = 1;
        else {
            fprintf(stderr, "laplace model diff: unrecognized option '%s'\n", argv[a]);
            return 2;
        }
    }

    LpModelDiffReport rep = { 0 };
    int rc = lp_model_diff(src_a, src_b, conninfo, layers, max_dim, &rep);
    if (rc != 0) {
        fprintf(stderr, "laplace model diff failed (rc=%d)\n", rc);
        return 1;
    }

    size_t show = top_k < rep.n_shared ? top_k : rep.n_shared;
    if (json) {
        printf("{\"source_a\":"); lp_fput_json(stdout, src_a);
        printf(",\"source_b\":"); lp_fput_json(stdout, src_b);
        printf(",\"shared_anchors\":%zu,\"dim\":%zu,\"scale\":%.9g,\"frobenius_rel\":%.9g,"
               "\"mean_residual\":%.9g,\"median_residual\":%.9g,\"top\":[",
               rep.n_shared, rep.dim, rep.scale, rep.frobenius_rel, rep.mean_residual, rep.median_residual);
        for (size_t i = 0; i < show; i++) {
            char hex[33]; lp_id_hex(&rep.entries[i].id, hex);
            if (i > 0) putchar(',');
            printf("{\"id\":\"%s\",\"text\":", hex);
            lp_fput_json(stdout, rep.entries[i].text);
            printf(",\"residual\":%.9g}", rep.entries[i].residual);
        }
        printf("]}\n");
    } else {
        printf("laplace model diff: %s vs %s\n", src_a, src_b);
        printf("  shared anchors %zu, subspace dim %zu, Procrustes scale %.6f, rel Frobenius %.6f, mean residual %.6f, median %.6f\n",
               rep.n_shared, rep.dim, rep.scale, rep.frobenius_rel, rep.mean_residual, rep.median_residual);
        for (size_t i = 0; i < show; i++) {
            char hex[33]; lp_id_hex(&rep.entries[i].id, hex);
            printf("  %3zu. %.6f  %s  %s\n", i + 1u, rep.entries[i].residual, hex, rep.entries[i].text);
        }
    }

    lp_model_diff_free(&rep);
    return 0;
}
