/* Mold-a-Model Fisher attribution, sparse plane operators, Laplacian Eigenmaps, and Gram-Schmidt/Procrustes embeddings. */
#include "mold_internal.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mkl.h>
#include <mkl_lapacke.h>

typedef struct {
    char  *key;
    lp_id  id;
    double mass;
} LineageMass;

static int cmp_mold_edge(const void *a, const void *b){
    const MoldEdge *x = a, *y = b;
    if (x->r != y->r) return x->r < y->r ? -1 : 1;
    return x->c < y->c ? -1 : (x->c > y->c ? 1 : 0);
}

CompactPlane lp_mold_compact_plane_from_raw(LpMoldPlaneKind kind, const char *tag,
                                            const int *rows, const int *cols, const double *weights,
                                            size_t n_edges, size_t n_vocab, size_t n_features){
    CompactPlane cp;
    memset(&cp, 0, sizeof cp);
    cp.kind = kind;
    cp.tag = tag ? tag : "trajectory";
    cp.plane_weight = 1.0;
    cp.row_abs = calloc(n_vocab, sizeof(double));
    cp.row_pos = calloc(n_vocab, sizeof(double));
    size_t max_col = (kind == LP_MOLD_PLANE_UNARY) ? (n_features ? n_features : 1u) : n_vocab;

    MoldEdge *ed = n_edges ? malloc(sizeof(MoldEdge) * n_edges) : NULL;
    size_t ne = 0;
    for (size_t e = 0; e < n_edges; e++) {
        int r = rows[e], c = cols[e];
        double w = weights ? weights[e] : 1.0;
        if (!isfinite(w) || w == 0.0) continue;
        if (r < 0 || (size_t)r >= n_vocab || c < 0) continue;
        if (kind != LP_MOLD_PLANE_UNARY && (size_t)c >= n_vocab) continue;
        if (kind == LP_MOLD_PLANE_UNARY && (size_t)c >= max_col) max_col = (size_t)c + 1u;
        ed[ne++] = (MoldEdge){ r, c, w };
    }
    cp.n_features = max_col;
    cp.col_abs = calloc(max_col ? max_col : 1u, sizeof(double));

    if (ne > 1u) {
        lp_sort(ed, ne, sizeof(MoldEdge), cmp_mold_edge);
        size_t out = 0;
        for (size_t i = 0; i < ne; i++) {
            if (out > 0 && ed[out - 1u].r == ed[i].r && ed[out - 1u].c == ed[i].c) {
                ed[out - 1u].w += ed[i].w;
            } else {
                ed[out++] = ed[i];
            }
        }
        size_t kept = 0;
        for (size_t i = 0; i < out; i++) {
            if (isfinite(ed[i].w) && ed[i].w != 0.0) ed[kept++] = ed[i];
        }
        ne = kept;
    }
    for (size_t i = 0; i < ne; i++) {
        double aw = fabs(ed[i].w);
        cp.row_abs[ed[i].r] += aw;
        if ((size_t)ed[i].c < max_col) cp.col_abs[ed[i].c] += aw;
        if (ed[i].w > 0.0) cp.row_pos[ed[i].r] += ed[i].w;
    }
    cp.ed = ed;
    cp.ne = ne;
    return cp;
}

void lp_mold_compact_plane_free(CompactPlane *cp){
    if (!cp) return;
    free(cp->ed);
    free(cp->row_abs);
    free(cp->row_pos);
    free(cp->col_abs);
    memset(cp, 0, sizeof *cp);
}

static lp_id lineage_key_id(const char *k){
    lp_id id = { { 0 } };
    if (!k || !*k) return id;
    if (strlen(k) == 32u && lp_id_unhex(k, &id)) return id;
    if (!lp_id_codepoints_utf8(k, strlen(k), &id)) {
        uint64_t h = lp_hash_bytes(k, strlen(k));
        memcpy(id.b, &h, sizeof h);
    }
    return id;
}

void lp_mold_compute_fisher_bp(const LpMoldSpec *spec, char ***witnesses_out,
                               int32_t **bp_out, size_t *count_out){
    size_t nl = 0, cap = 8;
    LineageMass *lm = malloc(sizeof *lm * cap);
    lp_strmap *seen = lp_strmap_sized(sizeof(size_t));

    if (spec->n_planes > 0 && spec->planes) {
        for (size_t p = 0; p < spec->n_planes; p++) {
            const LpMoldPlane *pl = &spec->planes[p];
            if (!pl->n_edges || (!pl->witnesses && !pl->lineages)) continue;
            double pw = (pl->plane_weight > 0.0) ? pl->plane_weight : 1.0;
            for (size_t i = 0; i < pl->n_edges; i++) {
                const char *k = (pl->lineages && pl->lineages[i])
                    ? pl->lineages[i]
                    : ((pl->witnesses && pl->witnesses[i]) ? pl->witnesses[i] : NULL);
                if (!k || !*k) continue;
                double w = (pl->weights ? fabs(pl->weights[i]) : 1.0) * pw;
                if (!isfinite(w) || !(w > 0.0)) continue;
                bool fresh = false;
                size_t *slot = lp_strmap_get(seen, k, strlen(k), &fresh);
                if (fresh) {
                    if (nl == cap) { cap *= 2u; lm = xrealloc(lm, sizeof *lm * cap); }
                    *slot = nl;
                    lm[nl++] = (LineageMass){ strdup(k), lineage_key_id(k), w };
                } else {
                    lm[*slot].mass += w;
                }
            }
        }
    } else if (spec->n_edges > 0 && (spec->edge_witnesses || spec->edge_lineages)) {
        for (size_t i = 0; i < spec->n_edges; i++) {
            const char *k = (spec->edge_lineages && spec->edge_lineages[i])
                ? spec->edge_lineages[i]
                : ((spec->edge_witnesses && spec->edge_witnesses[i]) ? spec->edge_witnesses[i] : NULL);
            if (!k || !*k) continue;
            double w = spec->weights ? fabs(spec->weights[i]) : 1.0;
            if (!isfinite(w) || !(w > 0.0)) continue;
            bool fresh = false;
            size_t *slot = lp_strmap_get(seen, k, strlen(k), &fresh);
            if (fresh) {
                if (nl == cap) { cap *= 2u; lm = xrealloc(lm, sizeof *lm * cap); }
                *slot = nl;
                lm[nl++] = (LineageMass){ strdup(k), lineage_key_id(k), w };
            } else {
                lm[*slot].mass += w;
            }
        }
    }
    if (nl == 0) {
        const char *fallback = (spec->name && *spec->name) ? spec->name : "Laplace";
        lm[0] = (LineageMass){ strdup(fallback), lineage_key_id(fallback), 1.0 };
        nl = 1;
    }
    lp_strmap_free(seen);

    double *masses = malloc(sizeof(double) * nl);
    lp_id *ids = malloc(sizeof(lp_id) * nl);
    int32_t *bp = calloc(nl, sizeof(int32_t));
    double total = 0.0;
    for (size_t i = 0; i < nl; i++) {
        masses[i] = lm[i].mass;
        ids[i] = lm[i].id;
        total += masses[i];
    }
    if (!(total > 0.0)) {
        for (size_t i = 0; i < nl; i++) masses[i] = 1.0;
    }
    if (!lp_fisher_shares_bp(masses, ids, nl, bp)) {
        bp[0] = 10000;
        for (size_t i = 1; i < nl; i++) bp[i] = 0;
    }
    free(masses);
    free(ids);

    char **names = malloc(sizeof(char *) * nl);
    for (size_t i = 0; i < nl; i++) names[i] = lm[i].key;
    free(lm);
    *witnesses_out = names;
    *bp_out = bp;
    *count_out = nl;
}

void lp_mold_sparse_apply_plane(const CompactPlane *pl, size_t eos_id,
                                const double *Y_in, double *Y_out, size_t n, size_t D){
    if (!pl || pl->ne == 0) {
        memcpy(Y_out, Y_in, sizeof(double) * n * D);
        return;
    }
    if (pl->kind == LP_MOLD_PLANE_UNARY) {
        size_t nf = pl->n_features ? pl->n_features : 1u;
        double *F = calloc(nf * D, sizeof(double));
        for (size_t e = 0; e < pl->ne; e++) {
            size_t r = (size_t)pl->ed[e].r, f = (size_t)pl->ed[e].c;
            double w = pl->ed[e].w;
            if (r >= n || f >= nf) continue;
            const double *in = Y_in + r * D;
            double *fo = F + f * D;
            for (size_t d = 0; d < D; d++) fo[d] += w * in[d];
        }
        for (size_t f = 0; f < nf; f++) {
            if (pl->col_abs[f] > 0.0) {
                double inv = 1.0 / pl->col_abs[f];
                double *fo = F + f * D;
                for (size_t d = 0; d < D; d++) fo[d] *= inv;
            }
        }
        memset(Y_out, 0, sizeof(double) * n * D);
        for (size_t e = 0; e < pl->ne; e++) {
            size_t r = (size_t)pl->ed[e].r, f = (size_t)pl->ed[e].c;
            double w = pl->ed[e].w;
            if (r >= n || f >= nf || !(pl->row_abs[r] > 0.0)) continue;
            double coeff = w / pl->row_abs[r];
            double *out = Y_out + r * D;
            const double *fo = F + f * D;
            for (size_t d = 0; d < D; d++) out[d] += coeff * fo[d];
        }
        for (size_t r = 0; r < n; r++) {
            if (!(pl->row_abs[r] > 0.0)) memcpy(Y_out + r * D, Y_in + r * D, sizeof(double) * D);
        }
        free(F);
        return;
    }

    memset(Y_out, 0, sizeof(double) * n * D);
    (void)eos_id;
    for (size_t r = 0; r < n; r++) {
        if (!(pl->row_abs[r] > 0.0)) {
            /* Keep zero-out-degree rows at identity inside hidden layers so
             * sparse/dangling tokens never inject a rank-1 collapse vector toward eos_id. */
            memcpy(Y_out + r * D, Y_in + r * D, sizeof(double) * D);
        }
    }
    for (size_t e = 0; e < pl->ne; e++) {
        size_t r = (size_t)pl->ed[e].r, c = (size_t)pl->ed[e].c;
        if (r >= n || c >= n || !(pl->row_abs[r] > 0.0)) continue;
        double coeff = pl->ed[e].w / pl->row_abs[r];
        double *out = Y_out + r * D;
        const double *in = Y_in + c * D;
        for (size_t d = 0; d < D; d++) out[d] += coeff * in[d];
    }
}

static size_t measure_matrix_rank(const float *M, size_t rows, size_t cols){
    size_t k = rows < cols ? rows : cols;
    if (!k) return 0;
    if (rows >= cols) {
        double *Md = malloc(sizeof(double) * rows * cols);
        double *G = calloc(cols * cols, sizeof(double));
        double *s = malloc(sizeof(double) * cols);
        for (size_t i = 0; i < rows * cols; i++) Md[i] = (double)M[i];
        cblas_dgemm(CblasRowMajor, CblasTrans, CblasNoTrans,
                    (MKL_INT)cols, (MKL_INT)cols, (MKL_INT)rows,
                    1.0, Md, (MKL_INT)cols, Md, (MKL_INT)cols, 0.0, G, (MKL_INT)cols);
        int rc = LAPACKE_dsyevd(LAPACK_ROW_MAJOR, 'N', 'U', (lapack_int)cols, G, (lapack_int)cols, s);
        size_t rank = 0;
        if (rc == 0 && s[cols - 1u] > 0.0) {
            double tol = s[cols - 1u] * 1e-12;
            for (size_t i = 0; i < cols; i++) if (s[i] > tol) rank++;
        }
        free(Md); free(G); free(s);
        return rank;
    }
    double *a = malloc(sizeof(double) * rows * cols);
    double *s = malloc(sizeof(double) * k);
    double *u = malloc(sizeof(double) * rows);
    double *vt = malloc(sizeof(double) * cols);
    for (size_t i = 0; i < rows * cols; i++) a[i] = (double)M[i];
    int rc = LAPACKE_dgesdd(LAPACK_ROW_MAJOR, 'N', (lapack_int)rows, (lapack_int)cols,
                            a, (lapack_int)cols, s, u, 1, vt, (lapack_int)cols);
    size_t rank = 0;
    if (rc == 0 && s[0] > 0.0) {
        double tol = s[0] * 1e-6;
        for (size_t i = 0; i < k; i++) if (s[i] > tol) rank++;
    }
    free(a); free(s); free(u); free(vt);
    return rank;
}

static double chebyshev_t(size_t m, double u){
    if (m == 0) return 1.0;
    if (m == 1) return u;
    double t0 = 1.0, t1 = u;
    for (size_t k = 2; k <= m; k++) {
        double t2 = 2.0 * u * t1 - t0;
        t0 = t1; t1 = t2;
    }
    return t1;
}

typedef struct { size_t idx; double deg; uint64_t hkey; } CoreCand;
static int cmp_core_cand_deg(const void *a, const void *b){
    const CoreCand *x = a, *y = b;
    if (x->deg != y->deg) return x->deg > y->deg ? -1 : 1;
    if (x->hkey != y->hkey) return x->hkey < y->hkey ? -1 : 1;
    return x->idx < y->idx ? -1 : (x->idx > y->idx ? 1 : 0);
}
static int cmp_core_cand_hilb(const void *a, const void *b){
    const CoreCand *x = a, *y = b;
    if (x->hkey != y->hkey) return x->hkey < y->hkey ? -1 : 1;
    return x->idx < y->idx ? -1 : (x->idx > y->idx ? 1 : 0);
}

static void ensure_core_connected(double *W, size_t nc, const size_t *core_v, const double *anchors4d){
    if (nc < 2u) return;
    double w_min = 0.0;
    for (size_t i = 0; i < nc; i++) {
        for (size_t j = i + 1u; j < nc; j++) {
            double a = 0.5 * ((W[i * nc + j] > 0.0 ? W[i * nc + j] : 0.0) +
                              (W[j * nc + i] > 0.0 ? W[j * nc + i] : 0.0));
            W[i * nc + j] = W[j * nc + i] = a;
            if (a > 0.0 && (w_min == 0.0 || a < w_min)) w_min = a;
        }
        W[i * nc + i] = 0.0;
    }
    double eps_bridge = (w_min > 0.0 ? w_min : 1.0) * (1.0 / 16777216.0);

    int *comp = malloc(sizeof(int) * nc);
    for (size_t i = 0; i < nc; i++) comp[i] = -1;
    size_t *queue = malloc(sizeof(size_t) * nc);
    int n_comp = 0;
    for (size_t s = 0; s < nc; s++) {
        if (comp[s] >= 0) continue;
        int cid = n_comp++;
        comp[s] = cid;
        size_t qh = 0, qt = 0;
        queue[qt++] = s;
        while (qh < qt) {
            size_t u = queue[qh++];
            for (size_t v = 0; v < nc; v++) {
                if (comp[v] < 0 && W[u * nc + v] > 0.0) {
                    comp[v] = cid;
                    queue[qt++] = v;
                }
            }
        }
    }
    if (n_comp > 1) {
        CoreCand *hc = malloc(sizeof(CoreCand) * nc);
        for (size_t i = 0; i < nc; i++) {
            lp_coord c;
            lp_coord_trunc(anchors4d + core_v[i] * 4u, &c);
            hc[i] = (CoreCand){ i, 0.0, lp_hilbert4(&c) };
        }
        lp_sort(hc, nc, sizeof(CoreCand), cmp_core_cand_hilb);
        for (size_t k = 0; k + 1u < nc; k++) {
            size_t a = hc[k].idx, b = hc[k + 1u].idx;
            if (comp[a] != comp[b]) {
                int old_c = comp[b], new_c = comp[a];
                W[a * nc + b] += eps_bridge;
                W[b * nc + a] += eps_bridge;
                for (size_t z = 0; z < nc; z++) if (comp[z] == old_c) comp[z] = new_c;
            }
        }
        free(hc);
    }
    free(queue);
    free(comp);
}

static size_t extract_symmetric_eigenmaps(const CompactPlane *pl, size_t n, const double *anchors4d,
                                          size_t want, double *out_modes){
    if (!pl || pl->ne == 0 || want == 0 || n < 3u) return 0;

    double *sym_deg = calloc(n, sizeof(double));
    if (pl->kind == LP_MOLD_PLANE_UNARY) {
        for (size_t e = 0; e < pl->ne; e++) {
            if (pl->ed[e].w > 0.0 && (size_t)pl->ed[e].r < n) sym_deg[pl->ed[e].r] += pl->ed[e].w;
        }
    } else {
        for (size_t e = 0; e < pl->ne; e++) {
            if (pl->ed[e].w > 0.0 && (size_t)pl->ed[e].r < n && (size_t)pl->ed[e].c < n && pl->ed[e].r != pl->ed[e].c) {
                sym_deg[pl->ed[e].r] += 0.5 * pl->ed[e].w;
                sym_deg[pl->ed[e].c] += 0.5 * pl->ed[e].w;
            }
        }
    }

    size_t n_pos = 0;
    for (size_t i = 0; i < n; i++) if (sym_deg[i] > 0.0) n_pos++;
    if (n_pos < 2u) { free(sym_deg); return 0; }

    CoreCand *cands = malloc(sizeof(CoreCand) * n);
    for (size_t i = 0; i < n; i++) {
        lp_coord c;
        lp_coord_trunc(anchors4d + i * 4u, &c);
        cands[i] = (CoreCand){ i, sym_deg[i], lp_hilbert4(&c) };
    }
    lp_sort(cands, n, sizeof(CoreCand), cmp_core_cand_deg);
    free(sym_deg);

    size_t nc = n_pos;
    if (nc > MOLD_CORE_MAX) nc = MOLD_CORE_MAX;
    if (nc < want + 2u) nc = (want + 2u <= n) ? (want + 2u) : n;
    if (nc > MOLD_CORE_MAX) nc = MOLD_CORE_MAX;
    if (nc < 3u) { free(cands); return 0; }
    size_t k_eig = want <= nc - 2u ? want : (nc - 2u);
    if (k_eig == 0) { free(cands); return 0; }

    size_t *core_v = malloc(sizeof(size_t) * nc);
    int *v_to_core = malloc(sizeof(int) * n);
    for (size_t i = 0; i < n; i++) v_to_core[i] = -1;
    for (size_t i = 0; i < nc; i++) {
        core_v[i] = cands[i].idx;
        v_to_core[core_v[i]] = (int)i;
    }
    free(cands);

    double *W = calloc(nc * nc, sizeof(double));
    double *U_core = NULL;
    double *f_pos_deg = NULL;

    if (pl->kind == LP_MOLD_PLANE_UNARY) {
        size_t nf = pl->n_features ? pl->n_features : 1u;
        U_core = calloc(nc * nf, sizeof(double));
        f_pos_deg = calloc(nf, sizeof(double));
        for (size_t e = 0; e < pl->ne; e++) {
            if (!(pl->ed[e].w > 0.0)) continue;
            size_t r = (size_t)pl->ed[e].r, f = (size_t)pl->ed[e].c;
            if (r >= n || f >= nf) continue;
            f_pos_deg[f] += pl->ed[e].w;
            if (v_to_core[r] >= 0) U_core[(size_t)v_to_core[r] * nf + f] += pl->ed[e].w;
        }
        for (size_t f = 0; f < nf; f++) {
            if (!(f_pos_deg[f] > 0.0)) continue;
            double inv_s = 1.0 / sqrt(f_pos_deg[f]);
            for (size_t ci = 0; ci < nc; ci++) U_core[ci * nf + f] *= inv_s;
        }
        cblas_dgemm(CblasRowMajor, CblasNoTrans, CblasTrans,
                    (MKL_INT)nc, (MKL_INT)nc, (MKL_INT)nf,
                    1.0, U_core, (MKL_INT)nf, U_core, (MKL_INT)nf, 0.0, W, (MKL_INT)nc);
        for (size_t ci = 0; ci < nc; ci++) W[ci * nc + ci] = 0.0;
    } else {
        for (size_t e = 0; e < pl->ne; e++) {
            if (!(pl->ed[e].w > 0.0)) continue;
            int r = pl->ed[e].r, c = pl->ed[e].c;
            if (r < 0 || (size_t)r >= n || c < 0 || (size_t)c >= n || r == c) continue;
            int cr = v_to_core[r], cc = v_to_core[c];
            if (cr >= 0 && cc >= 0) {
                W[(size_t)cr * nc + (size_t)cc] += 0.5 * pl->ed[e].w;
                W[(size_t)cc * nc + (size_t)cr] += 0.5 * pl->ed[e].w;
            }
        }
    }

    ensure_core_connected(W, nc, core_v, anchors4d);

    double *Y_core = calloc(nc * k_eig, sizeof(double));
    double *lambda = calloc(k_eig, sizeof(double));
    int erc = lp_eigenmap(W, nc, k_eig, Y_core, lambda);
    free(W);

    if (erc != 0) {
        free(Y_core); free(lambda); free(U_core); free(f_pos_deg);
        free(core_v); free(v_to_core);
        return 0;
    }

    memset(out_modes, 0, sizeof(double) * k_eig * n);
    for (size_t c = 0; c < k_eig; c++) {
        for (size_t ci = 0; ci < nc; ci++) {
            out_modes[c * n + core_v[ci]] = Y_core[ci * k_eig + c];
        }
    }

    if (nc < n) {
        double *leaf_num = calloc(n * k_eig, sizeof(double));
        double *leaf_deg = calloc(n, sizeof(double));
        if (pl->kind == LP_MOLD_PLANE_UNARY && U_core && f_pos_deg) {
            size_t nf = pl->n_features ? pl->n_features : 1u;
            double *F_modes = calloc(nf * k_eig, sizeof(double));
            cblas_dgemm(CblasRowMajor, CblasTrans, CblasNoTrans,
                        (MKL_INT)nf, (MKL_INT)k_eig, (MKL_INT)nc,
                        1.0, U_core, (MKL_INT)nf, Y_core, (MKL_INT)k_eig, 0.0, F_modes, (MKL_INT)k_eig);
            for (size_t e = 0; e < pl->ne; e++) {
                if (!(pl->ed[e].w > 0.0)) continue;
                size_t r = (size_t)pl->ed[e].r, f = (size_t)pl->ed[e].c;
                if (r >= n || f >= nf || v_to_core[r] >= 0 || !(f_pos_deg[f] > 0.0)) continue;
                double wf = pl->ed[e].w / sqrt(f_pos_deg[f]);
                leaf_deg[r] += pl->ed[e].w;
                for (size_t c = 0; c < k_eig; c++) leaf_num[r * k_eig + c] += wf * F_modes[f * k_eig + c];
            }
            free(F_modes);
        } else {
            for (size_t e = 0; e < pl->ne; e++) {
                if (!(pl->ed[e].w > 0.0)) continue;
                int r = pl->ed[e].r, col = pl->ed[e].c;
                if (r < 0 || (size_t)r >= n || col < 0 || (size_t)col >= n || r == col) continue;
                int cr = v_to_core[r], cc = v_to_core[col];
                if (cr < 0 && cc >= 0) {
                    double w = 0.5 * pl->ed[e].w;
                    leaf_deg[r] += w;
                    for (size_t k = 0; k < k_eig; k++) leaf_num[(size_t)r * k_eig + k] += w * Y_core[(size_t)cc * k_eig + k];
                } else if (cc < 0 && cr >= 0) {
                    double w = 0.5 * pl->ed[e].w;
                    leaf_deg[col] += w;
                    for (size_t k = 0; k < k_eig; k++) leaf_num[(size_t)col * k_eig + k] += w * Y_core[(size_t)cr * k_eig + k];
                }
            }
        }
        double min_denom = 1.0 / sqrt((double)nc);
        for (size_t c = 0; c < k_eig; c++) {
            double max_core = 0.0;
            for (size_t ci = 0; ci < nc; ci++) {
                double a = fabs(Y_core[ci * k_eig + c]);
                if (a > max_core) max_core = a;
            }
            if (!(max_core > 0.0)) max_core = 1.0;
            double denom = 1.0 - lambda[c];
            if (denom < min_denom) denom = min_denom;
            for (size_t i = 0; i < n; i++) {
                if (v_to_core[i] < 0 && leaf_deg[i] > 0.0) {
                    double v = leaf_num[i * k_eig + c] / (denom * leaf_deg[i]);
                    if (v > max_core) v = max_core;
                    else if (v < -max_core) v = -max_core;
                    out_modes[c * n + i] = v;
                }
            }
        }
        free(leaf_num);
        free(leaf_deg);
    }

    free(Y_core); free(lambda);
    free(U_core); free(f_pos_deg);
    free(core_v); free(v_to_core);
    return k_eig;
}

static size_t extract_asymmetric_causal_modes(const CompactPlane *pl, size_t n, const double *anchors4d,
                                              size_t want, double *out_modes){
    if (!pl || pl->kind == LP_MOLD_PLANE_UNARY || pl->ne == 0 || want == 0 || n < 2u) return 0;

    CoreCand *cands = malloc(sizeof(CoreCand) * n);
    size_t n_act = 0;
    for (size_t i = 0; i < n; i++) {
        double deg = pl->row_abs[i] + pl->col_abs[i];
        if (deg > 0.0) n_act++;
        lp_coord c;
        lp_coord_trunc(anchors4d + i * 4u, &c);
        cands[i] = (CoreCand){ i, deg, lp_hilbert4(&c) };
    }
    if (n_act < 2u) { free(cands); return 0; }
    lp_sort(cands, n, sizeof(CoreCand), cmp_core_cand_deg);

    size_t nc = n_act < MOLD_CORE_MAX ? n_act : MOLD_CORE_MAX;
    if (nc < 2u) { free(cands); return 0; }

    size_t *core_v = malloc(sizeof(size_t) * nc);
    int *v_to_core = malloc(sizeof(int) * n);
    for (size_t i = 0; i < n; i++) v_to_core[i] = -1;
    for (size_t i = 0; i < nc; i++) {
        core_v[i] = cands[i].idx;
        v_to_core[core_v[i]] = (int)i;
    }
    free(cands);

    double *P = calloc(nc * nc, sizeof(double));
    for (size_t e = 0; e < pl->ne; e++) {
        int r = pl->ed[e].r, c = pl->ed[e].c;
        if (r < 0 || (size_t)r >= n || c < 0 || (size_t)c >= n) continue;
        int cr = v_to_core[r], cc = v_to_core[c];
        if (cr >= 0 && cc >= 0 && pl->row_abs[r] > 0.0 && pl->col_abs[c] > 0.0) {
            P[(size_t)cr * nc + (size_t)cc] += pl->ed[e].w / sqrt(pl->row_abs[r] * pl->col_abs[c]);
        }
    }

    double *U = malloc(sizeof(double) * nc * nc);
    double *S = malloc(sizeof(double) * nc);
    double *Vt = malloc(sizeof(double) * nc * nc);
    int rc = LAPACKE_dgesdd(LAPACK_ROW_MAJOR, 'A', (lapack_int)nc, (lapack_int)nc,
                            P, (lapack_int)nc, S, U, (lapack_int)nc, Vt, (lapack_int)nc);
    free(P);
    if (rc != 0 || !(S[0] > 0.0)) {
        free(U); free(S); free(Vt); free(core_v); free(v_to_core);
        return 0;
    }

    size_t pairs_want = (want + 1u) / 2u;
    if (pairs_want > nc) pairs_want = nc;
    double tol = S[0] * 1e-9;

    double *u_leaf = (nc < n) ? calloc(n * pairs_want, sizeof(double)) : NULL;
    double *v_leaf = (nc < n) ? calloc(n * pairs_want, sizeof(double)) : NULL;
    if (nc < n) {
        for (size_t e = 0; e < pl->ne; e++) {
            int r = pl->ed[e].r, c = pl->ed[e].c;
            if (r < 0 || (size_t)r >= n || c < 0 || (size_t)c >= n) continue;
            if (!(pl->row_abs[r] > 0.0) || !(pl->col_abs[c] > 0.0)) continue;
            double p_rc = pl->ed[e].w / sqrt(pl->row_abs[r] * pl->col_abs[c]);
            int cr = v_to_core[r], cc = v_to_core[c];
            if (cr < 0 && cc >= 0) {
                for (size_t k = 0; k < pairs_want; k++)
                    if (S[k] > tol) u_leaf[(size_t)r * pairs_want + k] += (p_rc / S[k]) * Vt[k * nc + (size_t)cc];
            }
            if (cc < 0 && cr >= 0) {
                for (size_t k = 0; k < pairs_want; k++)
                    if (S[k] > tol) v_leaf[(size_t)c * pairs_want + k] += (p_rc / S[k]) * U[(size_t)cr * nc + k];
            }
        }
    }

    size_t emitted = 0;
    for (size_t k = 0; k < pairs_want && emitted < want; k++) {
        if (!(S[k] > tol)) break;
        double max_u = 0.0, max_v = 0.0;
        for (size_t ci = 0; ci < nc; ci++) {
            double au = fabs(U[ci * nc + k]), av = fabs(Vt[k * nc + ci]);
            if (au > max_u) max_u = au;
            if (av > max_v) max_v = av;
        }
        if (!(max_u > 0.0)) max_u = 1.0;
        if (!(max_v > 0.0)) max_v = 1.0;

        double *dst_u = out_modes + emitted * n;
        memset(dst_u, 0, sizeof(double) * n);
        for (size_t ci = 0; ci < nc; ci++) dst_u[core_v[ci]] = U[ci * nc + k];
        if (u_leaf) {
            for (size_t i = 0; i < n; i++) {
                if (v_to_core[i] < 0) {
                    double v = u_leaf[i * pairs_want + k];
                    if (v > max_u) v = max_u;
                    else if (v < -max_u) v = -max_u;
                    dst_u[i] = v;
                }
            }
        }
        emitted++;
        if (emitted >= want) break;

        double *dst_v = out_modes + emitted * n;
        memset(dst_v, 0, sizeof(double) * n);
        for (size_t ci = 0; ci < nc; ci++) dst_v[core_v[ci]] = Vt[k * nc + ci];
        if (v_leaf) {
            for (size_t i = 0; i < n; i++) {
                if (v_to_core[i] < 0) {
                    double v = v_leaf[i * pairs_want + k];
                    if (v > max_v) v = max_v;
                    else if (v < -max_v) v = -max_v;
                    dst_v[i] = v;
                }
            }
        }
        emitted++;
    }

    free(u_leaf); free(v_leaf);
    free(U); free(S); free(Vt);
    free(core_v); free(v_to_core);
    return emitted;
}

static void eval_curve_harmonic(double *const *tok_curves, const size_t *tok_lens, size_t n,
                                size_t harm_idx, double *out_vec){
    size_t deg = 1u + (harm_idx / 8u);
    size_t sub = harm_idx % 8u;
    size_t d = sub % 4u;
    int cross = (sub >= 4u);
    size_t d2 = (d + 1u) % 4u;
    for (size_t i = 0; i < n; i++) {
        const double *c4 = tok_curves[i];
        size_t m = tok_lens[i];
        double acc = 0.0;
        if (!cross) {
            for (size_t pos = 0; pos < m; pos++) {
                double u = m > 1u ? (2.0 * (double)pos / (double)(m - 1u) - 1.0) : 0.0;
                acc += chebyshev_t(deg, u) * c4[pos * 4u + d];
            }
            out_vec[i] = acc / (double)m;
        } else if (m >= 2u) {
            for (size_t pos = 0; pos + 1u < m; pos++) {
                double u = m > 2u ? (2.0 * (double)pos / (double)(m - 2u) - 1.0) : 0.0;
                acc += chebyshev_t(deg - 1u, u) * c4[pos * 4u + d] * c4[(pos + 1u) * 4u + d2];
            }
            out_vec[i] = acc / (double)(m - 1u);
        } else {
            out_vec[i] = c4[d] * c4[d2];
        }
    }
}

static void eval_s3_fourier_mode(const double *anchors4d, size_t n, size_t mode_idx, double *out_vec){
    /* Full-support deterministic trigonometric basis on B4/S3 coordinates:
     * guarantees dense, bounded, zero-mean features across all tokens with no
     * single-token one-hot norm spikes when plane eigenmaps are rank-deficient. */
    uint64_t s = ((uint64_t)mode_idx + 1ULL) * 0x9E3779B97F4A7C15ULL;
    double w[4];
    for (int d = 0; d < 4; d++) {
        s ^= s >> 30; s *= 0xBF58476D1CE4E5B9ULL; s ^= s >> 27; s *= 0x94D049BB133111EBULL; s ^= s >> 31;
        double u = (double)(s & 0xFFFFFFFFULL) / 4294967296.0;
        double freq = 1.0 + (double)((mode_idx / 8u) + 1u) * 1.6180339887498949;
        w[d] = (2.0 * u - 1.0) * freq * 3.14159265358979323846;
    }
    s ^= s >> 30; s *= 0xBF58476D1CE4E5B9ULL; s ^= s >> 27;
    double phase = ((double)(s & 0xFFFFFFFFULL) / 4294967296.0) * 6.28318530717958647692;
    double mean = 0.0;
    for (size_t i = 0; i < n; i++) {
        const double *a = anchors4d + i * 4u;
        double dot = a[0] * w[0] + a[1] * w[1] + a[2] * w[2] + a[3] * w[3];
        double v = cos(dot + phase);
        out_vec[i] = v;
        mean += v;
    }
    mean /= (double)(n ? n : 1u);
    for (size_t i = 0; i < n; i++) out_vec[i] -= mean;
}

void lp_mold_build_multiplane_embedding(const LpMoldSpec *spec, const CompactPlane *planes, size_t n_planes,
                                        const lp_tier0_record *t0, size_t n, size_t D,
                                        const double *anchors4d, float *E_out, size_t *rank_out, const MoldCurves *curves){
    size_t target_rank = D < n ? D : n;
    double *vecs = calloc(target_rank * n, sizeof(double));

    /* In-engine exports supply exact trajectory curves. A standalone
     * text export has caller-provided strings as its source material. */
    double **tok_curves = curves ? curves->points : calloc(n, sizeof(double *));
    size_t *tok_lens = curves ? curves->lengths : calloc(n, sizeof(size_t));
    if (!curves) {
        for (size_t i = 0; i < n; i++) {
            const char *s = (spec->tokens && spec->tokens[i]) ? spec->tokens[i] : "";
            size_t slen = strlen(s);
            size_t cap = slen ? slen : 1u;
            double *c4 = malloc(sizeof(double) * 4u * cap);
            size_t m = slen ? lp_text_scalar_curve(t0, (const uint8_t *)s, slen, c4, cap) : 0u;
            if (m == 0) {
                memcpy(c4, anchors4d + i * 4u, sizeof(double) * 4u);
                m = 1;
            }
            tok_curves[i] = c4;
            tok_lens[i] = m;
        }
    }

    size_t filled = 0;
    for (size_t c = 0; c < 4u && filled < target_rank; c++) {
        for (size_t i = 0; i < n; i++) vecs[filled * n + i] = anchors4d[i * 4u + c];
        filled++;
    }

    size_t curve_budget = target_rank > filled ? (target_rank - filled) / 4u : 0u;
    if (curve_budget < 4u && target_rank > filled) curve_budget = target_rank - filled < 4u ? target_rank - filled : 4u;
    if (curve_budget > 16u) curve_budget = 16u;
    size_t harm_cursor = 0;
    for (size_t ax = 0; ax < curve_budget && filled < target_rank; ax++) {
        eval_curve_harmonic(tok_curves, tok_lens, n, harm_cursor++, vecs + filled * n);
        filled++;
    }

    /* Priority spectral budget for the target readout plane (lm_head_plane) so
     * the low-rank embedding subspace preserves the dominant relational/causal
     * singular directions of the exact operator W_lm reconstructs. */
    size_t lm_pi = (spec->lm_head_plane < n_planes) ? spec->lm_head_plane : 0u;
    if (filled < target_rank && n_planes > 0 && planes[lm_pi].ne > 0) {
        size_t rem0 = target_rank - filled;
        size_t lm_budget = (n_planes > 1u) ? (rem0 / 3u) : rem0;
        if (lm_budget >= 2u) {
            double *modes = malloc(sizeof(double) * lm_budget * n);
            size_t got = 0;
            if (planes[lm_pi].kind == LP_MOLD_PLANE_TRAJECTORY || planes[lm_pi].kind == LP_MOLD_PLANE_RELATION) {
                got = extract_asymmetric_causal_modes(&planes[lm_pi], n, anchors4d, lm_budget, modes);
            }
            if (got < lm_budget) {
                size_t got2 = extract_symmetric_eigenmaps(&planes[lm_pi], n, anchors4d, lm_budget - got, modes + got * n);
                got += got2;
            }
            for (size_t k = 0; k < got && filled < target_rank; k++) {
                memcpy(vecs + filled * n, modes + k * n, sizeof(double) * n);
                filled++;
            }
            free(modes);
        }
    }

    size_t *p_ord = malloc(sizeof(size_t) * (n_planes ? n_planes : 1u));
    for (size_t p = 0; p < n_planes; p++) p_ord[p] = p;
    for (size_t i = 0; i < n_planes; i++) {
        size_t best = i;
        double bw = (planes[p_ord[i]].plane_weight > 0.0) ? planes[p_ord[i]].plane_weight : 1.0;
        for (size_t j = i + 1u; j < n_planes; j++) {
            double jw = (planes[p_ord[j]].plane_weight > 0.0) ? planes[p_ord[j]].plane_weight : 1.0;
            if (jw > bw + 1e-12 || (fabs(jw - bw) <= 1e-12 && p_ord[j] < p_ord[best])) {
                best = j; bw = jw;
            }
        }
        if (best != i) { size_t tmp = p_ord[i]; p_ord[i] = p_ord[best]; p_ord[best] = tmp; }
    }

    size_t sym_planes = 0, asym_planes = 0;
    double sym_w_sum = 0.0, asym_w_sum = 0.0;
    for (size_t p = 0; p < n_planes; p++) {
        if (planes[p].ne == 0) continue;
        double pw = (planes[p].plane_weight > 0.0) ? planes[p].plane_weight : 1.0;
        if (planes[p].kind == LP_MOLD_PLANE_METRIC || planes[p].kind == LP_MOLD_PLANE_UNARY ||
            planes[p].kind == LP_MOLD_PLANE_RELATION) {
            sym_planes++;
            sym_w_sum += pw;
        }
        if (planes[p].kind == LP_MOLD_PLANE_TRAJECTORY || planes[p].kind == LP_MOLD_PLANE_RELATION) {
            asym_planes++;
            asym_w_sum += pw;
        }
    }

    if (filled < target_rank && sym_planes > 0) {
        size_t rem = target_rank - filled;
        size_t sym_total = asym_planes > 0 ? (rem + 1u) / 2u : rem;
        double *modes = malloc(sizeof(double) * (sym_total ? sym_total : 1u) * n);
        double rem_w = sym_w_sum;
        for (size_t oi = 0; oi < n_planes && filled < target_rank && sym_total > 0; oi++) {
            size_t p = p_ord[oi];
            if (planes[p].ne == 0 || planes[p].kind == LP_MOLD_PLANE_TRAJECTORY) continue;
            double pw = (planes[p].plane_weight > 0.0) ? planes[p].plane_weight : 1.0;
            size_t ask = (rem_w > 0.0) ? (size_t)ceil((double)sym_total * (pw / rem_w)) : 1u;
            if (ask < 1u) ask = 1u;
            if (ask > sym_total) ask = sym_total;
            if (ask > target_rank - filled) ask = target_rank - filled;
            rem_w -= pw;
            size_t got = extract_symmetric_eigenmaps(&planes[p], n, anchors4d, ask, modes);
            for (size_t k = 0; k < got && filled < target_rank && sym_total > 0; k++) {
                memcpy(vecs + filled * n, modes + k * n, sizeof(double) * n);
                filled++;
                sym_total--;
            }
        }
        free(modes);
    }

    if (filled < target_rank && asym_planes > 0) {
        size_t rem = target_rank - filled;
        double *modes = malloc(sizeof(double) * (rem ? rem : 1u) * n);
        double rem_w = asym_w_sum;
        for (size_t oi = 0; oi < n_planes && filled < target_rank; oi++) {
            size_t p = p_ord[oi];
            if (planes[p].ne == 0) continue;
            if (planes[p].kind != LP_MOLD_PLANE_TRAJECTORY && planes[p].kind != LP_MOLD_PLANE_RELATION) continue;
            double pw = (planes[p].plane_weight > 0.0) ? planes[p].plane_weight : 1.0;
            size_t avail = target_rank - filled;
            size_t ask = (rem_w > 0.0) ? (size_t)ceil((double)avail * (pw / rem_w)) : 2u;
            if (ask < 2u) ask = 2u;
            if (ask > avail) ask = avail;
            rem_w -= pw;
            size_t got = extract_asymmetric_causal_modes(&planes[p], n, anchors4d, ask, modes);
            for (size_t k = 0; k < got && filled < target_rank; k++) {
                memcpy(vecs + filled * n, modes + k * n, sizeof(double) * n);
                filled++;
            }
        }
        free(modes);
    }
    free(p_ord);

    size_t fourier_cursor = 0;
    while (filled < target_rank) {
        eval_s3_fourier_mode(anchors4d, n, fourier_cursor++, vecs + filled * n);
        filled++;
    }

    /* Zero-mean non-anchor spectral columns so E starts orthogonal to the
     * constant 1-vector (no global mean drift into layers or readout). */
    for (size_t c = 4u; c < target_rank; c++) {
        double *vc = vecs + c * n;
        double m = 0.0;
        for (size_t i = 0; i < n; i++) m += vc[i];
        m /= (double)n;
        for (size_t i = 0; i < n; i++) vc[i] -= m;
    }

    if (lp_gram_schmidt(vecs, target_rank, n) != 0) {
        double *basis_chk = calloc(target_rank * n, sizeof(double));
        size_t basis_n = 0, unit_seed = 0;
        for (size_t c = 0; c < target_rank; c++) {
            double *vc = vecs + c * n;
            for (int attempt = 0; ; attempt++) {
                if (attempt > 0) {
                    if (attempt <= 16) {
                        eval_curve_harmonic(tok_curves, tok_lens, n, harm_cursor++, vc);
                    } else if (attempt <= 128) {
                        eval_s3_fourier_mode(anchors4d, n, fourier_cursor++, vc);
                    } else {
                        memset(vc, 0, sizeof(double) * n);
                        vc[unit_seed % n] = 1.0;
                        unit_seed++;
                    }
                    if (c >= 4u) {
                        double m = 0.0;
                        for (size_t i = 0; i < n; i++) m += vc[i];
                        m /= (double)n;
                        for (size_t i = 0; i < n; i++) vc[i] -= m;
                    }
                }
                if (lp_qr_basis_append(basis_chk, &basis_n, target_rank, n, vc, 1e-9, NULL) == 1)
                    break;
            }
        }
        if (lp_gram_schmidt(vecs, target_rank, n) != 0) {
            memcpy(vecs, basis_chk, sizeof(double) * target_rank * n);
        }
        free(basis_chk);
    }

    if (!curves) {
        MoldCurves local = {tok_curves,tok_lens};
        lp_mold_free_curves(&local,n);
    }

    if (target_rank >= 4u) {
        double *A4 = malloc(sizeof(double) * n * 4u);
        for (size_t i = 0; i < n; i++) for (size_t c = 0; c < 4u; c++) A4[i * 4u + c] = vecs[c * n + i];
        double R4[16], scale = 1.0;
        if (lp_procrustes(A4, anchors4d, n, 4u, R4, &scale) == 0) {
            double *oriented = malloc(sizeof(double) * n * 4u);
            cblas_dgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans,
                        (MKL_INT)n, 4, 4, 1.0, A4, 4, R4, 4, 0.0, oriented, 4);
            for (size_t c = 0; c < 4u; c++) for (size_t i = 0; i < n; i++) vecs[c * n + i] = oriented[i * 4u + c];
            free(oriented);
        }
        free(A4);
    }

    double scale_n = sqrt((double)n);
    for (size_t i = 0; i < n; i++) {
        double ss = 0.0;
        for (size_t c = 0; c < target_rank; c++) {
            double v = vecs[c * n + i] * scale_n;
            E_out[i * D + c] = (float)v;
            ss += v * v;
        }
        for (size_t c = target_rank; c < D; c++) E_out[i * D + c] = 0.0f;
        /* Place every token on the exact same RMS hypersphere (||E[i]||_2 = sqrt(D))
         * so localized eigenvectors cannot create 40x residual-scale disparities. */
        double inv_rms = 1.0 / sqrt(ss / (double)D + 1e-12);
        for (size_t c = 0; c < target_rank; c++) E_out[i * D + c] = (float)((double)E_out[i * D + c] * inv_rms);
    }

    free(vecs);
    *rank_out = measure_matrix_rank(E_out, n, D);
}
