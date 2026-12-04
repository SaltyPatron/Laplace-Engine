#include "codecs.h"
#include "gguf_writer.h"
#include "safetensors_writer.h"
#include "laplace/linalg.h"
#include "laplace/os.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mkl.h>
#include <mkl_lapacke.h>

/* ---- CPU Mold-a-Model Analytic Zero-Crosstalk Compiler (Sequence 25 / Export.md §25.2-25.7):
 *   1. Open Merkle BLAKE3-128 vocabulary (laplace.vocab.blake3_ids + tokenizer.ggml.tokens)
 *   2. Exact integer-conserved Fisher attribution via lp_fisher_shares_bp (SUM(share_bp) == 10000)
 *   3. Zero-crosstalk multi-plane orthonormal embedding Q ((1/n) E^T E = I):
 *        - Plane 1: canonical 4D S^3/B^4 entity.coord anchors
 *        - Plane 2: ordered tier0.bin 4D codepoint Chebyshev curve harmonics (separates anagrams)
 *        - Plane 3: symmetric affinity Laplacian Eigenmaps via lp_eigenmap (+ Nyström extension for leaves)
 *        - Plane 4: asymmetric causal trajectory & directed relation singular modes (+ Nyström extension)
 *        Fused via lp_gram_schmidt (Q^T Q = I) and gauge-locked on axes 0..3 onto anchors4d via lp_procrustes.
 *   4. Per-layer, per-head operator compilation + multi-step causal residual chain calibration (pos = 1..K -> EOS). */

enum {
    MOLD_CORE_MAX = 384,
    MOLD_CHAIN_HORIZON = 6
};

typedef struct {
    char  *key;
    lp_id  id;
    double mass;
} LineageMass;

typedef struct { int r, c; double w; } MoldEdge;

typedef struct {
    LpMoldPlaneKind kind;
    const char     *tag;
    MoldEdge       *ed;
    size_t          ne;
    double         *row_abs;    /* sum of |w| per row (length n_vocab) */
    double         *row_pos;    /* sum of max(w, 0) per row (length n_vocab) */
    double         *col_abs;    /* sum of |w| per col (length n_vocab or n_features) */
    size_t          n_features; /* for UNARY: max(col) + 1 */
} CompactPlane;

static int cmp_mold_edge(const void *a, const void *b){
    const MoldEdge *x = a, *y = b;
    if (x->r != y->r) return x->r < y->r ? -1 : 1;
    return x->c < y->c ? -1 : (x->c > y->c ? 1 : 0);
}

static CompactPlane compact_plane_from_raw(LpMoldPlaneKind kind, const char *tag,
                                           const int *rows, const int *cols, const double *weights,
                                           size_t n_edges, size_t n_vocab, size_t n_features){
    CompactPlane cp;
    memset(&cp, 0, sizeof cp);
    cp.kind = kind;
    cp.tag = tag ? tag : "trajectory";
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

static void compact_plane_free(CompactPlane *cp){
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

/* Exact integer-conserved Fisher attribution across ALL planes via Native's lp_fisher_shares_bp (SUM == 10000). */
static void compute_fisher_bp(const LpMoldSpec *spec, char ***witnesses_out,
                              int32_t **bp_out, size_t *count_out){
    size_t nl = 0, cap = 8;
    LineageMass *lm = malloc(sizeof *lm * cap);
    lp_strmap *seen = lp_strmap_sized(sizeof(size_t));

    if (spec->n_planes > 0 && spec->planes) {
        for (size_t p = 0; p < spec->n_planes; p++) {
            const LpMoldPlane *pl = &spec->planes[p];
            if (!pl->n_edges || (!pl->witnesses && !pl->lineages)) continue;
            for (size_t i = 0; i < pl->n_edges; i++) {
                const char *k = (pl->lineages && pl->lineages[i])
                    ? pl->lineages[i]
                    : ((pl->witnesses && pl->witnesses[i]) ? pl->witnesses[i] : NULL);
                if (!k || !*k) continue;
                double w = pl->weights ? fabs(pl->weights[i]) : 1.0;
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

/* Exact degree-normalized sparse operator application: Y_out = O_plane(Y_in). Zero magic smoothing scalars. */
static void sparse_apply_plane(const CompactPlane *pl, size_t eos_id,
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
    size_t safe_eos = eos_id < n ? eos_id : 0u;
    for (size_t r = 0; r < n; r++) {
        if (!(pl->row_abs[r] > 0.0)) {
            const double *src = (pl->kind == LP_MOLD_PLANE_TRAJECTORY) ? (Y_in + safe_eos * D) : (Y_in + r * D);
            memcpy(Y_out + r * D, src, sizeof(double) * D);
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

/* Compute dense SVD rank of M (rows x cols, row-major f32) via M^T M (D x D) when rows >= cols. */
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

/* Ensure symmetric core affinity W (nc x nc) has a single connected component by bridging disconnected components
 * along 4D Hilbert order with minimal positive conductance, so lp_eigenmap's trivial lambda_0 = 0 is unique. */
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
    double eps_bridge = (w_min > 0.0 ? w_min : 1.0) * (1.0 / 16777216.0); /* 2^-24 */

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

/* Plane 3: Extract symmetric harmonic modes via Native's lp_eigenmap + Nyström extension for out-of-core leaves. */
static size_t extract_symmetric_eigenmaps(const CompactPlane *pl, size_t n, const double *anchors4d,
                                          size_t want, double *out_modes /* want * n */){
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

    /* Nyström harmonic extension for out-of-core leaves i not in C:
     * f_c(i) = (1 / (max(1 - lambda_c, 1/sqrt(nc)) * d_i)) * sum_{j in C} A_{ij} Y_core[j, c]. */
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
            double denom = 1.0 - lambda[c];
            if (denom < min_denom) denom = min_denom;
            for (size_t i = 0; i < n; i++) {
                if (v_to_core[i] < 0 && leaf_deg[i] > 0.0) {
                    out_modes[c * n + i] = leaf_num[i * k_eig + c] / (denom * leaf_deg[i]);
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

/* Plane 4: Extract asymmetric causal trajectory & signed directed relation singular pairs [u_k, v_k]
 * from degree-normalized transition operator P_tilde = D_out^-1/2 W D_in^-1/2 + Nyström singular extension. */
static size_t extract_asymmetric_causal_modes(const CompactPlane *pl, size_t n, const double *anchors4d,
                                              size_t want, double *out_modes /* want * n */){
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
        double *dst_u = out_modes + emitted * n;
        memset(dst_u, 0, sizeof(double) * n);
        for (size_t ci = 0; ci < nc; ci++) dst_u[core_v[ci]] = U[ci * nc + k];
        if (u_leaf) {
            for (size_t i = 0; i < n; i++) if (v_to_core[i] < 0) dst_u[i] = u_leaf[i * pairs_want + k];
        }
        emitted++;
        if (emitted >= want) break;

        double *dst_v = out_modes + emitted * n;
        memset(dst_v, 0, sizeof(double) * n);
        for (size_t ci = 0; ci < nc; ci++) dst_v[core_v[ci]] = Vt[k * nc + ci];
        if (v_leaf) {
            for (size_t i = 0; i < n; i++) if (v_to_core[i] < 0) dst_v[i] = v_leaf[i * pairs_want + k];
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

/* Zero-crosstalk multi-plane embedding:
 *   [4D S^3/B^4 coords | 4D curve harmonics | symmetric lp_eigenmap | asymmetric causal modes]
 * fused via lp_gram_schmidt (Q^T Q = I) and gauge-locked on axes 0..3 onto anchors4d via lp_procrustes. */
static void build_multiplane_embedding(const LpMoldSpec *spec, const CompactPlane *planes, size_t n_planes,
                                       const lp_tier0_record *t0, size_t n, size_t D,
                                       const double *anchors4d, float *E_out, size_t *rank_out){
    size_t target_rank = D < n ? D : n;
    double *vecs = calloc(target_rank * n, sizeof(double));

    double **tok_curves = calloc(n, sizeof(double *));
    size_t *tok_lens = calloc(n, sizeof(size_t));
    if (t0) {
        lp_text *cp_tx = lp_text_new(t0);
        for (size_t i = 0; i < n; i++) {
            const char *s = (spec->tokens && spec->tokens[i]) ? spec->tokens[i] : "";
            size_t slen = strlen(s), pos = 0, m = 0, mcap = 16;
            double *c4 = malloc(sizeof(double) * 4u * mcap);
            while (pos < slen) {
                size_t p0 = pos;
                uint32_t cp = 0;
                if (!lp_utf8_next((const uint8_t *)s, slen, &pos, &cp)) break;
                if (m == mcap) { mcap *= 2u; c4 = xrealloc(c4, sizeof(double) * 4u * mcap); }
                lp_ref cr = lp_text_decompose(cp_tx, (const uint8_t *)(s + p0), pos - p0, NULL, NULL);
                lp_coord_xyzm(&cr.c, c4 + m * 4u);
                m++;
            }
            if (m == 0) {
                memcpy(c4, anchors4d + i * 4u, sizeof(double) * 4u);
                m = 1;
            }
            tok_curves[i] = c4;
            tok_lens[i] = m;
        }
        if (cp_tx) lp_text_free(cp_tx);
    } else {
        for (size_t i = 0; i < n; i++) {
            tok_curves[i] = malloc(sizeof(double) * 4u);
            memcpy(tok_curves[i], anchors4d + i * 4u, sizeof(double) * 4u);
            tok_lens[i] = 1;
        }
    }

    /* Plane 1 (axes 0..3): canonical 4D S^3 / B^4 entity.coord anchors. */
    size_t filled = 0;
    for (size_t c = 0; c < 4u && filled < target_rank; c++) {
        for (size_t i = 0; i < n; i++) vecs[filled * n + i] = anchors4d[i * 4u + c];
        filled++;
    }

    /* Plane 2: ordered tier0.bin 4D codepoint curve Chebyshev harmonics (separates anagrams "dog" != "god"). */
    size_t curve_budget = target_rank > filled ? (target_rank - filled) / 4u : 0u;
    if (curve_budget < 4u && target_rank > filled) curve_budget = target_rank - filled < 4u ? target_rank - filled : 4u;
    if (curve_budget > 16u) curve_budget = 16u;
    size_t harm_cursor = 0;
    for (size_t ax = 0; ax < curve_budget && filled < target_rank; ax++) {
        eval_curve_harmonic(tok_curves, tok_lens, n, harm_cursor++, vecs + filled * n);
        filled++;
    }

    /* Plane 3: symmetric affinity Laplacian Eigenmaps via lp_eigenmap (+ Nyström extension for leaves). */
    size_t sym_planes = 0, asym_planes = 0;
    for (size_t p = 0; p < n_planes; p++) {
        if (planes[p].ne == 0) continue;
        if (planes[p].kind == LP_MOLD_PLANE_METRIC || planes[p].kind == LP_MOLD_PLANE_UNARY ||
            planes[p].kind == LP_MOLD_PLANE_RELATION)
            sym_planes++;
        if (planes[p].kind == LP_MOLD_PLANE_TRAJECTORY || planes[p].kind == LP_MOLD_PLANE_RELATION)
            asym_planes++;
    }

    if (filled < target_rank && sym_planes > 0) {
        size_t rem = target_rank - filled;
        size_t sym_total = asym_planes > 0 ? (rem + 1u) / 2u : rem;
        size_t per_sym = (sym_total + sym_planes - 1u) / sym_planes;
        if (per_sym < 1u) per_sym = 1u;
        double *modes = malloc(sizeof(double) * per_sym * n);
        for (size_t p = 0; p < n_planes && filled < target_rank && sym_total > 0; p++) {
            if (planes[p].ne == 0 || planes[p].kind == LP_MOLD_PLANE_TRAJECTORY) continue;
            size_t ask = per_sym < sym_total ? per_sym : sym_total;
            if (ask > target_rank - filled) ask = target_rank - filled;
            size_t got = extract_symmetric_eigenmaps(&planes[p], n, anchors4d, ask, modes);
            for (size_t k = 0; k < got && filled < target_rank && sym_total > 0; k++) {
                memcpy(vecs + filled * n, modes + k * n, sizeof(double) * n);
                filled++;
                sym_total--;
            }
        }
        free(modes);
    }

    /* Plane 4: asymmetric causal trajectory & signed directed relation modes (+ Nyström extension). */
    if (filled < target_rank && asym_planes > 0) {
        size_t rem = target_rank - filled;
        size_t per_asym = (rem + asym_planes - 1u) / asym_planes;
        if (per_asym < 2u) per_asym = 2u;
        double *modes = malloc(sizeof(double) * per_asym * n);
        for (size_t p = 0; p < n_planes && filled < target_rank; p++) {
            if (planes[p].ne == 0) continue;
            if (planes[p].kind != LP_MOLD_PLANE_TRAJECTORY && planes[p].kind != LP_MOLD_PLANE_RELATION) continue;
            size_t ask = target_rank - filled;
            if (ask > per_asym) ask = per_asym;
            size_t got = extract_asymmetric_causal_modes(&planes[p], n, anchors4d, ask, modes);
            for (size_t k = 0; k < got && filled < target_rank; k++) {
                memcpy(vecs + filled * n, modes + k * n, sizeof(double) * n);
                filled++;
            }
        }
        free(modes);
    }

    while (filled < target_rank) {
        eval_curve_harmonic(tok_curves, tok_lens, n, harm_cursor++, vecs + filled * n);
        filled++;
    }

    /* Ensure all target_rank candidate vectors are linearly independent before calling lp_gram_schmidt,
     * replacing any degenerate candidate column cleanly while keeping rows 0..3 intact when full-rank. */
    if (lp_gram_schmidt(vecs, target_rank, n) != 0) {
        double *basis_chk = malloc(sizeof(double) * target_rank * n);
        size_t unit_seed = 0;
        for (size_t c = 0; c < target_rank; c++) {
            double *vc = vecs + c * n;
            double *qc = basis_chk + c * n;
            for (int attempt = 0; ; attempt++) {
                if (attempt > 0) {
                    if (attempt <= 32) {
                        eval_curve_harmonic(tok_curves, tok_lens, n, harm_cursor++, vc);
                    } else {
                        memset(vc, 0, sizeof(double) * n);
                        vc[unit_seed % n] = 1.0;
                        unit_seed++;
                    }
                }
                memcpy(qc, vc, sizeof(double) * n);
                for (int pass = 0; pass < 2; pass++) {
                    for (size_t prev = 0; prev < c; prev++) {
                        const double *qp = basis_chk + prev * n;
                        double dot = 0.0;
                        for (size_t i = 0; i < n; i++) dot += qc[i] * qp[i];
                        for (size_t i = 0; i < n; i++) qc[i] -= dot * qp[i];
                    }
                }
                double n2 = 0.0;
                for (size_t i = 0; i < n; i++) n2 += qc[i] * qc[i];
                if (n2 > 1e-18) {
                    double inv = 1.0 / sqrt(n2);
                    for (size_t i = 0; i < n; i++) qc[i] *= inv;
                    break;
                }
            }
        }
        if (lp_gram_schmidt(vecs, target_rank, n) != 0) {
            memcpy(vecs, basis_chk, sizeof(double) * target_rank * n);
        }
        free(basis_chk);
    }

    for (size_t i = 0; i < n; i++) free(tok_curves[i]);
    free(tok_curves); free(tok_lens);

    /* Gauge-lock axes 0..3 onto canonical 4D entity.coord anchors via lp_procrustes (det R = +1).
     * Because R4 is orthogonal (R4^T R4 = I_4), rotating vecs[0..3] by R4 preserves exact global Q^T Q = I! */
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

    /* Scale orthonormal columns Q by sqrt(n) so (1/n) E_out^T E_out = I directly in the exported checkpoint
     * with zero inter-plane crosstalk and preserved B^4 radial depth on axes 0..3. */
    double scale_n = sqrt((double)n);
    for (size_t i = 0; i < n; i++) {
        for (size_t c = 0; c < target_rank; c++) E_out[i * D + c] = (float)(vecs[c * n + i] * scale_n);
        for (size_t c = target_rank; c < D; c++) E_out[i * D + c] = 0.0f;
    }

    free(vecs);
    *rank_out = measure_matrix_rank(E_out, n, D);
}

static void rows_rmsnorm_f32(const float *x, float *y, size_t n, size_t d, double eps){
    for (size_t i = 0; i < n; i++) {
        double ss = 0.0;
        for (size_t c = 0; c < d; c++) ss += (double)x[i * d + c] * x[i * d + c];
        double inv = 1.0 / sqrt(ss / (double)d + eps);
        for (size_t c = 0; c < d; c++) y[i * d + c] = (float)(x[i * d + c] * inv);
    }
}

static void apply_llama_rope_f32(float *vec, size_t n_heads, size_t hd, size_t pos, double rope_base){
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

/* ---- Multi-step causal residual chain extraction & propagation (pos = 1..K -> EOS) ---- */
typedef struct {
    size_t toks[MOLD_CHAIN_HORIZON + 1]; /* toks[0] = BOS, toks[1..len] = v_1..v_len */
    size_t len;                          /* 2 <= len <= MOLD_CHAIN_HORIZON */
    int    ends_in_eos;
} CausalChain;

static size_t build_causal_chains(const CompactPlane *lm_plane, size_t n, size_t bos_id, size_t eos_id,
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
            extra += (cur.len - 1u); /* positions 2..cur.len */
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

/* Propagate one layer across a causal sequence H_seq ((seq_len) x D) with exact interleaved RoPE, GQA softmax, & SwiGLU. */
static void propagate_sequence_layer(float *H_seq, size_t seq_len, size_t D, size_t NH, size_t NKV, size_t HD, size_t FF,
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

/* Compile readout head (V x D) from post-NL RMSNormed states across BOTH pos = 1 and multi-step chains pos = 2..K -> EOS,
 * using closed-form inverse-softmax log-odds targets and Tikhonov-regularized SVD. */
static void synthesize_readout(const LpMoldSpec *spec, const CompactPlane *lm_plane,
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
        double *row_floors = malloc(sizeof(double) * na);
        double *u_sum = calloc(k, sizeof(double));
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
            for (size_t z = 0; z < k; z++) u_sum[z] += ur[z] * rf;
        }

        double *UtT = calloc(k * n, sizeof(double));
        for (size_t z = 0; z < k; z++) {
            double base = u_sum[z];
            double *row = UtT + z * n;
            for (size_t j = 0; j < n; j++) row[j] = base;
        }
        free(u_sum);

        for (size_t ai = 0; ai < na; ai++) {
            size_t r = act_tok[ai];
            double rf = row_floors[ai];
            const double *ur = U + ai * k;
            if (act_eos[ai] || lm_plane->row_pos[r] <= 0.0) {
                double vk = (double)(n > 1u ? (n - 1u) : 1u);
                double target = spec->lm_head_set_mode ? 0.0 : (rf + log(vk * (1.0 - delta) / delta));
                double dlt = target - rf;
                for (size_t z = 0; z < k; z++) UtT[z * n + safe_eos] += ur[z] * dlt;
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
                for (size_t z = 0; z < k; z++) UtT[z * n + c] += ur[z] * dlt;
            }
        }
        free(row_floors);

        double ridge = (S[0] * 1e-3) * (S[0] * 1e-3);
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

static int emit_tensor(lp_gguf_writer *gw, lp_st_writer *sw, const char *name,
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

/* Compile layer L: EACH head h fills ONLY its own [h*HD, (h+1)*HD) rows from its declared substrate plane,
 * with multi-hop compositions on higher layers via repeated exact operator application (zero heuristic blends). */
static void compile_layer_per_head(size_t L, size_t NL, size_t n, size_t D, size_t NH, size_t NKV, size_t HD, size_t FF,
                                   size_t eos_id, const double *Xd,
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

    for (size_t h = 0; h < NH; h++) {
        size_t pi = head_planes ? (head_planes[h] % n_planes) : (h % n_planes);
        size_t occ_idx = plane_occ[pi]++;
        const CompactPlane *pl = &planes[pi];

        /* Layer L applies (L + 1)-step composition on sequential/relational planes so each layer realizes its exact hop depth. */
        sparse_apply_plane(pl, eos_id, Xd, MX, n, D);
        if (L > 0 && (pl->kind == LP_MOLD_PLANE_TRAJECTORY || pl->kind == LP_MOLD_PLANE_RELATION)) {
            size_t extra_steps = L < 3u ? L : 3u;
            for (size_t st = 0; st < extra_steps; st++) {
                sparse_apply_plane(pl, eos_id, MX, MX_step, n, D);
                double w_prev = (double)(st + 1u) / (double)(st + 2u);
                double w_cur = 1.0 - w_prev;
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

        size_t kv = h / group;
        size_t mode_base = (occ_idx * HD) % D;

        for (size_t j = 0; j < HD; j++) {
            size_t qrow = h * HD + j;
            size_t krow = kv * HD + j;
            size_t mode = (mode_base + j) % D;
            if (rcB == 0 && SB[mode] > 0.0) {
                double sgn = sqrt(SB[mode]) * depth_gain;
                for (size_t c = 0; c < D; c++) {
                    wq[qrow * D + c] = (float)(sgn * UB[c * D + mode]);
                    wk_acc[krow * D + c] += sgn * VtB[mode * D + c] * inv_g;
                }
            }
            if (rcT == 0 && ST[mode] > 0.0) {
                double sgn = sqrt(ST[mode]) * depth_gain / sqrt((double)NH);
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

    /* Layer L FFN: compile SwiGLU (gate/up/down) from this layer's declared ffn_plane! */
    const CompactPlane *fpl = &planes[ffn_plane % n_planes];
    sparse_apply_plane(fpl, eos_id, Xd, MX, n, D);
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
        double ffn_norm = depth_gain / sqrt((double)(FF / D ? (FF / D) : 1u));
        for (size_t z = 0; z < FF; z++) {
            size_t mode = z % D;
            size_t harmonic_band = z / D;
            double phase_sign = (harmonic_band & 1u) ? -1.0 : 1.0;
            double band_scale = 1.0 / (double)(1u + harmonic_band);
            double sf = (ST[mode] > 0.0 ? sqrt(ST[mode]) : 0.0) * ffn_norm * band_scale;
            double sg = (SB[mode] > 0.0 ? sqrt(SB[mode]) : 1.0) * band_scale * phase_sign;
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

int lp_mold_export(const LpMoldSpec *spec){
    if (!spec || !spec->out_path || !spec->tokens || spec->n_vocab < 4u
        || spec->hidden_dim < 8u || !spec->n_layers || !spec->n_heads || !spec->n_kv_heads
        || (spec->n_heads % spec->n_kv_heads) != 0
        || (spec->hidden_dim % spec->n_heads) != 0
        || ((spec->hidden_dim / spec->n_heads) % 2u) != 0
        || (spec->format != 0 && spec->format != 1)) {
        return -1;
    }
    if (!lp_mkl_reproducible()) return -1;

    const size_t n = spec->n_vocab, D = spec->hidden_dim, NL = spec->n_layers;
    const size_t NH = spec->n_heads, NKV = spec->n_kv_heads, HD = D / NH;
    const size_t FF = spec->ffn_dim ? spec->ffn_dim : (D * 4u);
    const double eps = spec->rms_eps > 0.0 ? spec->rms_eps : 1e-5;
    const double rope_base = spec->rope_base > 0.0 ? spec->rope_base : 10000.0;

    const lp_tier0_record *t0 = T0 ? T0 : lp_tier0_map(NULL);
    if (!t0) return -1;
    lp_text *tx = lp_text_new(t0);
    if (!tx) return -1;

    uint8_t *ids16 = malloc(16u * n);
    double *anchors = malloc(sizeof(double) * 4u * n);
    for (size_t i = 0; i < n; i++) {
        const char *ts = spec->tokens[i] ? spec->tokens[i] : "";
        lp_ref tr = lp_text_decompose(tx, (const uint8_t *)ts, strlen(ts), NULL, NULL);
        if (spec->token_ids) {
            static const lp_id zero = { { 0 } };
            lp_id id = lp_id_eq(&spec->token_ids[i], &zero) ? tr.id : spec->token_ids[i];
            memcpy(ids16 + i * 16u, id.b, 16u);
        } else {
            memcpy(ids16 + i * 16u, tr.id.b, 16u);
        }
        if (spec->coords4d) {
            for (size_t c = 0; c < 4; c++) anchors[i * 4u + c] = spec->coords4d[i * 4u + c];
        } else {
            double c4[4];
            lp_coord_xyzm(&tr.c, c4);
            for (size_t c = 0; c < 4; c++) anchors[i * 4u + c] = c4[c];
        }
    }
    lp_text_free(tx);

    size_t n_planes = (spec->n_planes > 0 && spec->planes) ? spec->n_planes : 1u;
    CompactPlane *cplanes = calloc(n_planes, sizeof(CompactPlane));
    if (spec->n_planes > 0 && spec->planes) {
        for (size_t p = 0; p < n_planes; p++) {
            const LpMoldPlane *pl = &spec->planes[p];
            cplanes[p] = compact_plane_from_raw(pl->kind, pl->tag, pl->rows, pl->cols, pl->weights,
                                                pl->n_edges, n, pl->n_features);
        }
    } else {
        cplanes[0] = compact_plane_from_raw(LP_MOLD_PLANE_TRAJECTORY, "trajectory",
                                            spec->rows, spec->cols, spec->weights,
                                            spec->n_edges, n, n);
    }
    size_t lm_pi = (spec->lm_head_plane < n_planes) ? spec->lm_head_plane : 0u;

    char **witnesses = NULL;
    int32_t *share_bp = NULL;
    size_t n_witness = 0;
    compute_fisher_bp(spec, &witnesses, &share_bp, &n_witness);

    float *E = calloc(n * D, sizeof(float));
    float *X = calloc(n * D, sizeof(float));
    float *H_cal = calloc(n * D, sizeof(float));
    float *H_norm = calloc(n * D, sizeof(float));
    float *head = calloc(n * D, sizeof(float));
    size_t rank = 0;
    build_multiplane_embedding(spec, cplanes, n_planes, t0, n, D, anchors, E, &rank);
    rows_rmsnorm_f32(E, X, n, D, eps);
    memcpy(H_cal, E, sizeof(float) * n * D);
    free(anchors);

    lp_gguf_writer *gw = NULL;
    lp_st_writer *sw = NULL;
    if (spec->format == 0) {
        gw = lp_gguf_writer_create(spec->out_path);
        if (!gw) goto fail_writers;
    } else {
        sw = lp_st_writer_create(spec->out_path);
        if (!sw) goto fail_writers;
    }

    const char *mname = (spec->name && *spec->name) ? spec->name : "laplace-molded";
    int rc = 0;

    if (gw) {
        const char **ggml_tokens = malloc(sizeof(char *) * n);
        char **owned_tokens = calloc(n, sizeof(char *));
        float *scores = malloc(sizeof(float) * n);
        int32_t *tok_types = malloc(sizeof(int32_t) * n);
        lp_strmap *seen_tok = lp_strmap_sized(sizeof(uint8_t));
        uint32_t unk_id = (spec->bos_id != 0) ? 0u : (uint32_t)spec->eos_id;
        int found_unk = 0;
        for (size_t i = 0; i < n; i++) {
            const char *raw = (spec->tokens && spec->tokens[i] && *spec->tokens[i]) ? spec->tokens[i] : NULL;
            const char *chosen = raw;
            if (!chosen) {
                char tmp[48];
                uint64_t hi = 0;
                memcpy(&hi, ids16 + i * 16u, sizeof hi);
                snprintf(tmp, sizeof tmp, "<lp:%016llx>", (unsigned long long)hi);
                owned_tokens[i] = strdup(tmp);
                chosen = owned_tokens[i];
            }
            size_t clen = strlen(chosen);
            int is_byte = (clen == 6 && chosen[0] == '<' && chosen[1] == '0' && chosen[2] == 'x' && chosen[5] == '>');
            int is_ctrl = (!strcmp(chosen, "<s>") || !strcmp(chosen, "</s>")
                           || !strcmp(chosen, "<bos>") || !strcmp(chosen, "<eos>")
                           || i == (size_t)spec->bos_id || i == (size_t)spec->eos_id);
            int is_unk = (!strcmp(chosen, "<unk>") || (spec->bos_id != 0 && i == 0u && !is_ctrl));
            if (!is_unk && !is_ctrl && !is_byte && chosen[0] != '<') {
                int has_lead = (clen >= 3 && (uint8_t)chosen[0] == 0xE2 && (uint8_t)chosen[1] == 0x96 && (uint8_t)chosen[2] == 0x81);
                size_t nspaces = 0;
                for (size_t k = 0; k < clen; k++) if (chosen[k] == ' ') nspaces++;
                if (!has_lead || nspaces > 0) {
                    char *sp = malloc(clen + (has_lead ? 0u : 3u) + nspaces * 2u + 1u);
                    size_t w = 0;
                    if (!has_lead) { sp[w++] = (char)0xE2; sp[w++] = (char)0x96; sp[w++] = (char)0x81; }
                    for (size_t k = 0; k < clen; k++) {
                        if (chosen[k] == ' ') { sp[w++] = (char)0xE2; sp[w++] = (char)0x96; sp[w++] = (char)0x81; }
                        else sp[w++] = chosen[k];
                    }
                    sp[w] = 0;
                    free(owned_tokens[i]);
                    owned_tokens[i] = sp;
                    chosen = sp;
                }
            }
            bool fresh = false;
            lp_strmap_get(seen_tok, chosen, strlen(chosen), &fresh);
            if (!fresh) {
                char uniq[96];
                snprintf(uniq, sizeof uniq, "%s#%zu", chosen, i);
                for (size_t salt = 0; ; salt++) {
                    bool ufresh = false;
                    lp_strmap_get(seen_tok, uniq, strlen(uniq), &ufresh);
                    if (ufresh) break;
                    snprintf(uniq, sizeof uniq, "<lp:%zu:%zu>", i, salt);
                }
                free(owned_tokens[i]);
                owned_tokens[i] = strdup(uniq);
                chosen = owned_tokens[i];
            }
            ggml_tokens[i] = chosen;
            if (!found_unk && !strcmp(chosen, "<unk>")) {
                unk_id = (uint32_t)i;
                found_unk = 1;
            }
            if (is_unk) { tok_types[i] = 2; scores[i] = -1000.0f; }
            else if (is_ctrl) { tok_types[i] = 3; scores[i] = 0.0f; }
            else if (is_byte) { tok_types[i] = 6; scores[i] = -100.0f; }
            else { tok_types[i] = 1; scores[i] = -1.0f - (float)i / (float)(n + 1u); }
        }
        lp_strmap_free(seen_tok);

        const char **ptags = malloc(sizeof(char *) * n_planes);
        for (size_t p = 0; p < n_planes; p++) ptags[p] = cplanes[p].tag;

        rc |= lp_gguf_writer_add_str(gw, "general.architecture", "llama");
        rc |= lp_gguf_writer_add_str(gw, "general.name", mname);
        rc |= lp_gguf_writer_add_u32(gw, "general.file_type", spec->f16_weights ? 1u : 0u);
        rc |= lp_gguf_writer_add_str(gw, "tokenizer.ggml.model", "t5");
        rc |= lp_gguf_writer_add_str_array(gw, "tokenizer.ggml.tokens", ggml_tokens, n);
        rc |= lp_gguf_writer_add_f32_array(gw, "tokenizer.ggml.scores", scores, n);
        rc |= lp_gguf_writer_add_i32_array(gw, "tokenizer.ggml.token_type", tok_types, n);
        rc |= lp_gguf_writer_add_u32(gw, "tokenizer.ggml.unk_token_id", unk_id);
        rc |= lp_gguf_writer_add_u32(gw, "tokenizer.ggml.bos_token_id", (uint32_t)spec->bos_id);
        rc |= lp_gguf_writer_add_u32(gw, "tokenizer.ggml.eos_token_id", (uint32_t)spec->eos_id);
        rc |= lp_gguf_writer_add_u32(gw, "tokenizer.ggml.padding_token_id", (uint32_t)spec->eos_id);
        rc |= lp_gguf_writer_add_bool(gw, "tokenizer.ggml.add_bos_token", 1);
        rc |= lp_gguf_writer_add_bool(gw, "tokenizer.ggml.add_eos_token", 0);
        rc |= lp_gguf_writer_add_bool(gw, "tokenizer.ggml.add_space_prefix", 1);
        rc |= lp_gguf_writer_add_str(gw, "laplace.tokenizer.scheme", "laplace-blake3-v1");
        rc |= lp_gguf_writer_add_u32(gw, "laplace.vocab.size", (uint32_t)n);
        rc |= lp_gguf_writer_add_u8_array(gw, "laplace.vocab.blake3_ids", ids16, 16u * n);
        rc |= lp_gguf_writer_add_str_array(gw, "laplace.mold.planes", ptags, n_planes);
        rc |= lp_gguf_writer_add_str(gw, "laplace.mold.lm_head_plane", cplanes[lm_pi].tag);
        free(ptags);
        for (size_t i = 0; i < n; i++) free(owned_tokens[i]);
        free(owned_tokens); free(ggml_tokens); free(scores); free(tok_types);
        rc |= lp_gguf_writer_add_u32(gw, "laplace.mold.embedding_rank", (uint32_t)rank);
        rc |= lp_gguf_writer_add_u32(gw, "laplace.mold.fisher_total_bp", 10000u);
        rc |= lp_gguf_writer_add_str_array(gw, "laplace.mold.witnesses", (const char *const *)witnesses, n_witness);
        rc |= lp_gguf_writer_add_i32_array(gw, "laplace.mold.share_bp", share_bp, n_witness);
        rc |= lp_gguf_writer_add_u64(gw, "laplace.mold.raw_weight_bytes_retained", 0u);
        rc |= lp_gguf_writer_add_bool(gw, "laplace.mold.tied_embeddings", spec->tied_embeddings ? 1 : 0);
        rc |= lp_gguf_writer_add_u32(gw, "llama.vocab_size", (uint32_t)n);
        rc |= lp_gguf_writer_add_u32(gw, "llama.embedding_length", (uint32_t)D);
        rc |= lp_gguf_writer_add_u32(gw, "llama.block_count", (uint32_t)NL);
        rc |= lp_gguf_writer_add_u32(gw, "llama.attention.head_count", (uint32_t)NH);
        rc |= lp_gguf_writer_add_u32(gw, "llama.attention.head_count_kv", (uint32_t)NKV);
        rc |= lp_gguf_writer_add_u32(gw, "llama.feed_forward_length", (uint32_t)FF);
        rc |= lp_gguf_writer_add_u32(gw, "llama.context_length", 2048u);
        rc |= lp_gguf_writer_add_u32(gw, "llama.rope.dimension_count", (uint32_t)HD);
        rc |= lp_gguf_writer_add_f32(gw, "llama.rope.freq_base", (float)rope_base);
        rc |= lp_gguf_writer_add_f32(gw, "llama.attention.layer_norm_rms_epsilon", (float)eps);
    } else if (sw) {
        char numbuf[64];
        rc |= lp_st_writer_add_meta(sw, "format", "pt");
        rc |= lp_st_writer_add_meta(sw, "general.architecture", "llama");
        rc |= lp_st_writer_add_meta(sw, "general.name", mname);
        rc |= lp_st_writer_add_meta(sw, "laplace.tokenizer.scheme", "laplace-blake3-v1");
        snprintf(numbuf, sizeof numbuf, "%zu", n);
        rc |= lp_st_writer_add_meta(sw, "laplace.vocab.size", numbuf);
        snprintf(numbuf, sizeof numbuf, "%zu", rank);
        rc |= lp_st_writer_add_meta(sw, "laplace.mold.embedding_rank", numbuf);
        rc |= lp_st_writer_add_meta(sw, "laplace.mold.fisher_total_bp", "10000");
        rc |= lp_st_writer_add_meta(sw, "laplace.mold.raw_weight_bytes_retained", "0");
        rc |= lp_st_writer_add_meta(sw, "laplace.mold.tied_embeddings", spec->tied_embeddings ? "true" : "false");
        rc |= lp_st_writer_add_meta(sw, "laplace.mold.lm_head_plane", cplanes[lm_pi].tag);

        size_t wlen_est = 16;
        for (size_t i = 0; i < n_witness; i++) wlen_est += strlen(witnesses[i]) + 24u;
        char *wlist = calloc(1, wlen_est), *slist = calloc(1, n_witness * 24u + 16u);
        for (size_t i = 0; i < n_witness; i++) {
            if (i > 0) { strcat(wlist, ","); strcat(slist, ","); }
            strcat(wlist, witnesses[i]);
            char sb[24]; snprintf(sb, sizeof sb, "%d", share_bp[i]);
            strcat(slist, sb);
        }
        rc |= lp_st_writer_add_meta(sw, "laplace.mold.witnesses", wlist);
        rc |= lp_st_writer_add_meta(sw, "laplace.mold.share_bp", slist);
        free(wlist); free(slist);
    }

    uint64_t emb_dims[2] = { (uint64_t)D, (uint64_t)n };
    rc |= emit_tensor(gw, sw, gw ? "token_embd.weight" : "model.embed_tokens.weight",
                      emb_dims, 2, E, spec->f16_weights);

    size_t bos_idx = ((size_t)spec->bos_id < n) ? (size_t)spec->bos_id : 0u;
    size_t eos_idx = ((size_t)spec->eos_id < n) ? (size_t)spec->eos_id : 0u;

    /* Extract multi-step causal residual chains [BOS, v_1, ..., v_m] (pos = 1..K -> EOS) for exact multi-step readout calibration. */
    CausalChain *chains = NULL;
    size_t n_extra_states = 0;
    size_t n_chains = build_causal_chains(&cplanes[lm_pi], n, bos_idx, eos_idx, &chains, &n_extra_states);
    size_t seq_stride = MOLD_CHAIN_HORIZON + 1u;
    float *H_seqs = n_chains ? calloc(n_chains * seq_stride * D, sizeof(float)) : NULL;
    for (size_t ci = 0; ci < n_chains; ci++) {
        for (size_t p = 0; p <= chains[ci].len; p++) {
            memcpy(H_seqs + (ci * seq_stride + p) * D, E + chains[ci].toks[p] * D, sizeof(float) * D);
        }
    }

    double *Xd = malloc(sizeof(double) * n * D);
    float *ones = malloc(sizeof(float) * D);
    for (size_t c = 0; c < D; c++) ones[c] = 1.0f;

    size_t qdim = NH * HD, kdim = NKV * HD;
    float *wq = calloc(qdim * D, sizeof(float));
    float *wk = calloc(kdim * D, sizeof(float));
    float *wv = calloc(kdim * D, sizeof(float));
    float *wo = calloc(D * qdim, sizeof(float));
    float *fg = calloc(FF * D, sizeof(float));
    float *fu = calloc(FF * D, sizeof(float));
    float *fd = calloc(D * FF, sizeof(float));
    float *cal_q = malloc(sizeof(float) * n * qdim);
    float *cal_k = malloc(sizeof(float) * n * kdim);
    float *cal_v = malloc(sizeof(float) * n * kdim);
    float *cal_vfull = malloc(sizeof(float) * n * qdim);
    float *cal_out = malloc(sizeof(float) * n * D);
    float *cal_g = malloc(sizeof(float) * n * FF);
    float *cal_u = malloc(sizeof(float) * n * FF);
    float *h_bos = malloc(sizeof(float) * D);
    float *h_bos_norm = malloc(sizeof(float) * D);
    float *k_bos = malloc(sizeof(float) * kdim);
    float *v_bos = malloc(sizeof(float) * kdim);
    float *v_bos_full = malloc(sizeof(float) * qdim);
    float *bos_out = malloc(sizeof(float) * D);
    float *bos_g = malloc(sizeof(float) * FF);
    float *bos_u = malloc(sizeof(float) * FF);
    memcpy(h_bos, E + bos_idx * D, sizeof(float) * D);

    float *seq_norm = n_chains ? malloc(sizeof(float) * seq_stride * D) : NULL;
    float *seq_q = n_chains ? malloc(sizeof(float) * seq_stride * qdim) : NULL;
    float *seq_k = n_chains ? malloc(sizeof(float) * seq_stride * kdim) : NULL;
    float *seq_v = n_chains ? malloc(sizeof(float) * seq_stride * kdim) : NULL;
    float *seq_vf = n_chains ? malloc(sizeof(float) * seq_stride * qdim) : NULL;
    float *seq_out = n_chains ? malloc(sizeof(float) * seq_stride * D) : NULL;
    float *seq_g = n_chains ? malloc(sizeof(float) * seq_stride * FF) : NULL;
    float *seq_u = n_chains ? malloc(sizeof(float) * seq_stride * FF) : NULL;

    for (size_t L = 0; L < NL; L++) {
        rows_rmsnorm_f32(H_cal, H_norm, n, D, eps);
        for (size_t i = 0; i < n * D; i++) Xd[i] = (double)H_norm[i];

        const size_t *hp = (spec->layer_specs && spec->layer_specs[L].head_planes) ? spec->layer_specs[L].head_planes : NULL;
        size_t fp = spec->layer_specs ? spec->layer_specs[L].ffn_plane : (L + 1u == NL ? lm_pi : (L % n_planes));

        compile_layer_per_head(L, NL, n, D, NH, NKV, HD, FF, eos_idx,
                               Xd, cplanes, n_planes, hp, fp,
                               wq, wk, wv, wo, fg, fu, fd);

        /* 1. Propagate pos = 1 causal block on [BOS (pos=0), tok_i (pos=1)] across all n vocabulary entries. */
        rows_rmsnorm_f32(h_bos, h_bos_norm, 1u, D, eps);
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, 1, (MKL_INT)kdim, (MKL_INT)D,
                    1.0f, h_bos_norm, (MKL_INT)D, wk, (MKL_INT)D, 0.0f, k_bos, (MKL_INT)kdim);
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, 1, (MKL_INT)kdim, (MKL_INT)D,
                    1.0f, h_bos_norm, (MKL_INT)D, wv, (MKL_INT)D, 0.0f, v_bos, (MKL_INT)kdim);

        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, (MKL_INT)n, (MKL_INT)qdim, (MKL_INT)D,
                    1.0f, H_norm, (MKL_INT)D, wq, (MKL_INT)D, 0.0f, cal_q, (MKL_INT)qdim);
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, (MKL_INT)n, (MKL_INT)kdim, (MKL_INT)D,
                    1.0f, H_norm, (MKL_INT)D, wk, (MKL_INT)D, 0.0f, cal_k, (MKL_INT)kdim);
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, (MKL_INT)n, (MKL_INT)kdim, (MKL_INT)D,
                    1.0f, H_norm, (MKL_INT)D, wv, (MKL_INT)D, 0.0f, cal_v, (MKL_INT)kdim);

        size_t gqa_g = NH / NKV;
        double inv_sqrt_hd = 1.0 / sqrt((double)HD);
        for (size_t h = 0; h < NH; h++) {
            size_t kv = h / gqa_g;
            memcpy(v_bos_full + h * HD, v_bos + kv * HD, sizeof(float) * HD);
        }
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, 1, (MKL_INT)D, (MKL_INT)qdim,
                    1.0f, v_bos_full, (MKL_INT)qdim, wo, (MKL_INT)qdim, 0.0f, bos_out, (MKL_INT)D);
        for (size_t c = 0; c < D; c++) h_bos[c] += bos_out[c];

        for (size_t i = 0; i < n; i++) {
            float *qi = cal_q + i * qdim;
            float *ki = cal_k + i * kdim;
            float *vi = cal_v + i * kdim;
            apply_llama_rope_f32(qi, NH, HD, 1u, rope_base);
            apply_llama_rope_f32(ki, NKV, HD, 1u, rope_base);
            for (size_t h = 0; h < NH; h++) {
                size_t kv = h / gqa_g;
                const float *qh = qi + h * HD;
                const float *k0 = k_bos + kv * HD;
                const float *k1 = ki + kv * HD;
                const float *v0 = v_bos + kv * HD;
                const float *v1 = vi + kv * HD;
                double s0 = 0.0, s1 = 0.0;
                for (size_t j = 0; j < HD; j++) {
                    s0 += (double)qh[j] * (double)k0[j];
                    s1 += (double)qh[j] * (double)k1[j];
                }
                s0 *= inv_sqrt_hd;
                s1 *= inv_sqrt_hd;
                double sm = s0 > s1 ? s0 : s1;
                double e0 = exp(s0 - sm), e1 = exp(s1 - sm);
                double w0 = e0 / (e0 + e1), w1 = e1 / (e0 + e1);
                float *dst = cal_vfull + i * qdim + h * HD;
                for (size_t j = 0; j < HD; j++) dst[j] = (float)(w0 * (double)v0[j] + w1 * (double)v1[j]);
            }
        }
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, (MKL_INT)n, (MKL_INT)D, (MKL_INT)qdim,
                    1.0f, cal_vfull, (MKL_INT)qdim, wo, (MKL_INT)qdim, 0.0f, cal_out, (MKL_INT)D);
        for (size_t i = 0; i < n * D; i++) H_cal[i] += cal_out[i];

        rows_rmsnorm_f32(h_bos, h_bos_norm, 1u, D, eps);
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, 1, (MKL_INT)FF, (MKL_INT)D,
                    1.0f, h_bos_norm, (MKL_INT)D, fg, (MKL_INT)D, 0.0f, bos_g, (MKL_INT)FF);
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, 1, (MKL_INT)FF, (MKL_INT)D,
                    1.0f, h_bos_norm, (MKL_INT)D, fu, (MKL_INT)D, 0.0f, bos_u, (MKL_INT)FF);
        for (size_t j = 0; j < FF; j++) {
            double gv = (double)bos_g[j];
            bos_g[j] = (float)((gv / (1.0 + exp(-gv))) * (double)bos_u[j]);
        }
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, 1, (MKL_INT)D, (MKL_INT)FF,
                    1.0f, bos_g, (MKL_INT)FF, fd, (MKL_INT)FF, 0.0f, bos_out, (MKL_INT)D);
        for (size_t c = 0; c < D; c++) h_bos[c] += bos_out[c];

        rows_rmsnorm_f32(H_cal, H_norm, n, D, eps);
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, (MKL_INT)n, (MKL_INT)FF, (MKL_INT)D,
                    1.0f, H_norm, (MKL_INT)D, fg, (MKL_INT)D, 0.0f, cal_g, (MKL_INT)FF);
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, (MKL_INT)n, (MKL_INT)FF, (MKL_INT)D,
                    1.0f, H_norm, (MKL_INT)D, fu, (MKL_INT)D, 0.0f, cal_u, (MKL_INT)FF);
        for (size_t i = 0; i < n * FF; i++) {
            double gv = (double)cal_g[i];
            double silu = gv / (1.0 + exp(-gv));
            cal_g[i] = (float)(silu * (double)cal_u[i]);
        }
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, (MKL_INT)n, (MKL_INT)D, (MKL_INT)FF,
                    1.0f, cal_g, (MKL_INT)FF, fd, (MKL_INT)FF, 0.0f, cal_out, (MKL_INT)D);
        for (size_t i = 0; i < n * D; i++) H_cal[i] += cal_out[i];

        /* 2. Propagate exact multi-step causal residual chains [BOS, v_1, ..., v_m] (pos = 2..K -> EOS). */
        for (size_t ci = 0; ci < n_chains; ci++) {
            propagate_sequence_layer(H_seqs + ci * seq_stride * D, chains[ci].len + 1u, D, NH, NKV, HD, FF,
                                     eps, rope_base, wq, wk, wv, wo, fg, fu, fd,
                                     seq_norm, seq_q, seq_k, seq_v, seq_vf, seq_out, seq_g, seq_u);
        }

        char tname[160];
        uint64_t norm_d[1] = { (uint64_t)D };
        uint64_t qd[2] = { (uint64_t)D, (uint64_t)qdim };
        uint64_t kd[2] = { (uint64_t)D, (uint64_t)kdim };
        uint64_t od[2] = { (uint64_t)qdim, (uint64_t)D };
        uint64_t fgd[2] = { (uint64_t)D, (uint64_t)FF };
        uint64_t fdd[2] = { (uint64_t)FF, (uint64_t)D };

        if (gw) {
            snprintf(tname, sizeof tname, "blk.%zu.attn_norm.weight", L);
            rc |= emit_tensor(gw, NULL, tname, norm_d, 1, ones, 0);
            snprintf(tname, sizeof tname, "blk.%zu.attn_q.weight", L);
            rc |= emit_tensor(gw, NULL, tname, qd, 2, wq, spec->f16_weights);
            snprintf(tname, sizeof tname, "blk.%zu.attn_k.weight", L);
            rc |= emit_tensor(gw, NULL, tname, kd, 2, wk, spec->f16_weights);
            snprintf(tname, sizeof tname, "blk.%zu.attn_v.weight", L);
            rc |= emit_tensor(gw, NULL, tname, kd, 2, wv, spec->f16_weights);
            snprintf(tname, sizeof tname, "blk.%zu.attn_output.weight", L);
            rc |= emit_tensor(gw, NULL, tname, od, 2, wo, spec->f16_weights);
            snprintf(tname, sizeof tname, "blk.%zu.ffn_norm.weight", L);
            rc |= emit_tensor(gw, NULL, tname, norm_d, 1, ones, 0);
            snprintf(tname, sizeof tname, "blk.%zu.ffn_gate.weight", L);
            rc |= emit_tensor(gw, NULL, tname, fgd, 2, fg, spec->f16_weights);
            snprintf(tname, sizeof tname, "blk.%zu.ffn_up.weight", L);
            rc |= emit_tensor(gw, NULL, tname, fgd, 2, fu, spec->f16_weights);
            snprintf(tname, sizeof tname, "blk.%zu.ffn_down.weight", L);
            rc |= emit_tensor(gw, NULL, tname, fdd, 2, fd, spec->f16_weights);
        } else {
            snprintf(tname, sizeof tname, "model.layers.%zu.input_layernorm.weight", L);
            rc |= emit_tensor(NULL, sw, tname, norm_d, 1, ones, 0);
            snprintf(tname, sizeof tname, "model.layers.%zu.self_attn.q_proj.weight", L);
            rc |= emit_tensor(NULL, sw, tname, qd, 2, wq, spec->f16_weights);
            snprintf(tname, sizeof tname, "model.layers.%zu.self_attn.k_proj.weight", L);
            rc |= emit_tensor(NULL, sw, tname, kd, 2, wk, spec->f16_weights);
            snprintf(tname, sizeof tname, "model.layers.%zu.self_attn.v_proj.weight", L);
            rc |= emit_tensor(NULL, sw, tname, kd, 2, wv, spec->f16_weights);
            snprintf(tname, sizeof tname, "model.layers.%zu.self_attn.o_proj.weight", L);
            rc |= emit_tensor(NULL, sw, tname, od, 2, wo, spec->f16_weights);
            snprintf(tname, sizeof tname, "model.layers.%zu.post_attention_layernorm.weight", L);
            rc |= emit_tensor(NULL, sw, tname, norm_d, 1, ones, 0);
            snprintf(tname, sizeof tname, "model.layers.%zu.mlp.gate_proj.weight", L);
            rc |= emit_tensor(NULL, sw, tname, fgd, 2, fg, spec->f16_weights);
            snprintf(tname, sizeof tname, "model.layers.%zu.mlp.up_proj.weight", L);
            rc |= emit_tensor(NULL, sw, tname, fgd, 2, fu, spec->f16_weights);
            snprintf(tname, sizeof tname, "model.layers.%zu.mlp.down_proj.weight", L);
            rc |= emit_tensor(NULL, sw, tname, fdd, 2, fd, spec->f16_weights);
        }
    }

    /* Pack RMSNormed multi-step chain states (pos = 2..len -> EOS) alongside pos = 1 states for readout calibration. */
    float *X_chain = n_extra_states ? malloc(sizeof(float) * n_extra_states * D) : NULL;
    size_t *chain_tok = n_extra_states ? malloc(sizeof(size_t) * n_extra_states) : NULL;
    uint8_t *chain_eos = n_extra_states ? calloc(n_extra_states, 1u) : NULL;
    size_t c_at = 0;
    for (size_t ci = 0; ci < n_chains; ci++) {
        rows_rmsnorm_f32(H_seqs + ci * seq_stride * D, seq_norm, chains[ci].len + 1u, D, eps);
        for (size_t p = 2u; p <= chains[ci].len && c_at < n_extra_states; p++) {
            memcpy(X_chain + c_at * D, seq_norm + p * D, sizeof(float) * D);
            chain_tok[c_at] = chains[ci].toks[p];
            chain_eos[c_at] = (p == chains[ci].len && chains[ci].ends_in_eos) ? 1u : 0u;
            c_at++;
        }
    }

    rows_rmsnorm_f32(H_cal, H_norm, n, D, eps);
    synthesize_readout(spec, &cplanes[lm_pi], H_norm, X_chain, chain_tok, chain_eos, c_at, n, D, head);

    free(X_chain); free(chain_tok); free(chain_eos);
    free(chains); free(H_seqs);
    free(seq_norm); free(seq_q); free(seq_k); free(seq_v); free(seq_vf); free(seq_out); free(seq_g); free(seq_u);

    uint64_t out_norm_d[1] = { (uint64_t)D };
    rc |= emit_tensor(gw, sw, gw ? "output_norm.weight" : "model.norm.weight", out_norm_d, 1, ones, 0);
    if (!spec->tied_embeddings) {
        rc |= emit_tensor(gw, sw, gw ? "output.weight" : "lm_head.weight", emb_dims, 2, head, spec->f16_weights);
    }

    if (gw) { rc |= lp_gguf_writer_finalize(gw); lp_gguf_writer_free(gw); }
    if (sw) {
        rc |= lp_st_writer_finalize(sw);
        lp_st_writer_free(sw);
        if (rc == 0) {
            const char *sep = strrchr(spec->out_path, '/');
            const char *bsep = strrchr(spec->out_path, '\\');
            if (bsep && (!sep || bsep > sep)) sep = bsep;
            size_t dlen = sep ? (size_t)(sep - spec->out_path + 1) : 0u;
            char cfg_path[4096], tok_path[4096];
            if (dlen + 32u < sizeof cfg_path) {
                memcpy(cfg_path, spec->out_path, dlen); strcpy(cfg_path + dlen, "config.json");
                memcpy(tok_path, spec->out_path, dlen); strcpy(tok_path + dlen, "tokenizer.json");
                FILE *cf = fopen(cfg_path, "wb");
                if (cf) {
                    fprintf(cf,
                            "{\n"
                            "  \"architectures\": [\"LlamaForCausalLM\"],\n"
                            "  \"model_type\": \"llama\",\n"
                            "  \"vocab_size\": %zu,\n"
                            "  \"hidden_size\": %zu,\n"
                            "  \"intermediate_size\": %zu,\n"
                            "  \"num_hidden_layers\": %zu,\n"
                            "  \"num_attention_heads\": %zu,\n"
                            "  \"num_key_value_heads\": %zu,\n"
                            "  \"rms_norm_eps\": %.17g,\n"
                            "  \"rope_theta\": %.17g,\n"
                            "  \"bos_token_id\": %d,\n"
                            "  \"eos_token_id\": %d,\n"
                            "  \"tie_word_embeddings\": %s,\n"
                            "  \"laplace_tokenizer_scheme\": \"laplace-blake3-v1\",\n"
                            "  \"laplace_raw_weight_bytes_retained\": 0\n"
                            "}\n",
                            n, D, FF, NL, NH, NKV, eps, rope_base,
                            spec->bos_id, spec->eos_id,
                            spec->tied_embeddings ? "true" : "false");
                    fclose(cf);
                }
                FILE *tf = fopen(tok_path, "wb");
                if (tf) {
                    fputs("{\"version\":\"1.0\",\"model\":{\"type\":\"WordLevel\",\"vocab\":{", tf);
                    for (size_t i = 0; i < n; i++) {
                        if (i > 0) fputc(',', tf);
                        lp_fput_json(tf, spec->tokens[i] ? spec->tokens[i] : "<unk>");
                        fprintf(tf, ":%zu", i);
                    }
                    fputs("},\"unk_token\":\"<unk>\"}}", tf);
                    fclose(tf);
                }
            }
        }
    }

    printf("exported %s (%s): vocab %zu, dim %zu, rank %zu, planes %zu, chains %zu, fisher_bp 10000 (%zu witnesses), raw_weight_bytes_retained = 0\n",
           spec->out_path, spec->format == 1 ? "safetensors" : "gguf", n, D, rank, n_planes, n_chains, n_witness);

    free(Xd); free(ones); free(wq); free(wk); free(wv); free(wo); free(fg); free(fu); free(fd);
    free(cal_q); free(cal_k); free(cal_v); free(cal_vfull); free(cal_out); free(cal_g); free(cal_u);
    free(h_bos); free(h_bos_norm); free(k_bos); free(v_bos); free(v_bos_full); free(bos_out); free(bos_g); free(bos_u);
    for (size_t p = 0; p < n_planes; p++) compact_plane_free(&cplanes[p]);
    free(cplanes);
    free(ids16); free(E); free(X); free(H_cal); free(H_norm); free(head);
    for (size_t i = 0; i < n_witness; i++) free(witnesses[i]);
    free(witnesses); free(share_bp);
    return rc ? 1 : 0;

fail_writers:
    for (size_t p = 0; p < n_planes; p++) compact_plane_free(&cplanes[p]);
    free(cplanes);
    free(ids16); free(E); free(X); free(H_cal); free(H_norm); free(head);
    for (size_t i = 0; i < n_witness; i++) free(witnesses[i]);
    free(witnesses); free(share_bp);
    return -1;
}
