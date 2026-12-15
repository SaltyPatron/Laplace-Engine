/* Pure 4D substrate chess search inside Forward (Sequence 27.6 & 27.8, Conflicts C5 & K2):
 * legal gen + Syzygy tablebases + batched root COUPLE (FORWARD_SUFFIX + game-altitude [P0..Pn] GIN standings +
 * out-of-book 4D GiST KNN4D nomination + unpacked 4D entity.coord Fréchet/DTW trajectory field) + zero-DB-round-trip
 * multi-ply lookahead over TrajField and exact variant laws (zero classical MAT[7] / PSQT heuristics). */
#include "chess_search.h"
#include "chess_tablebase.h"
#include "laplace/os.h"
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

enum {
    SCORE_INF = 300000,
    SCORE_MATE = 200000,
    TRAJ_MAX_CURVES = 48,
    TRAJ_MAX_LEN = 16,
    TRAJ_POS_CAP = 512,
    MAX_SEARCH_LINE = 32
};

static uint64_t splitmix64(uint64_t x){
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

static uint64_t board_hash(const Bd *b){
    uint64_t h = splitmix64((uint64_t)b->side | ((uint64_t)b->rights[0] << 1) | ((uint64_t)b->rights[1] << 9) |
                            ((uint64_t)(uint8_t)b->ep << 17) | ((uint64_t)b->checks[0] << 25) | ((uint64_t)b->checks[1] << 33));
    for (int s = 0; s < 64; s++) {
        if (!b->sq[s]) continue;
        h ^= splitmix64(((uint64_t)(s + 1) << 8) ^ (uint64_t)(b->sq[s] + 16));
    }
    if (b->law && b->law->drops) {
        for (int c = 0; c < 2; c++) for (int p = 1; p <= 5; p++) {
            if (b->hand[c][p]) h ^= splitmix64(((uint64_t)(c * 8 + p) << 16) ^ b->hand[c][p]);
        }
    }
    return h;
}

uint64_t lp_chess_board_hash(const Bd *b){
    return b ? board_hash(b) : 0;
}

int lp_chess_move_uci(const Mv *m, const Bd *b, char out[8]){
    if (!m || !out) return 1;
    if (m->drop) {
        out[0] = ".PNBRQK"[m->drop <= KING ? m->drop : PAWN];
        out[1] = '@';
        out[2] = (char)('a' + (m->to & 7));
        out[3] = (char)('1' + (m->to >> 3));
        out[4] = 0;
        return 0;
    }
    int to = m->to;
    if (m->castle && !(b && b->c960)) {
        to = ((m->to & 7) > (m->from & 7)) ? ((m->from & ~7) + 6) : ((m->from & ~7) + 2);
    }
    char *o = out;
    *o++ = (char)('a' + (m->from & 7));
    *o++ = (char)('1' + (m->from >> 3));
    *o++ = (char)('a' + (to & 7));
    *o++ = (char)('1' + (to >> 3));
    if (m->promo) *o++ = ".pnbrqk"[m->promo <= KING ? m->promo : QUEEN];
    *o = 0;
    return 0;
}

static int count_pieces(const Bd *b){
    int n = 0;
    for (int s = 0; s < 64; s++) if (b->sq[s]) n++;
    return n;
}

static int is_capture(const Bd *b, const Mv *m){
    return !m->castle && !m->drop && (b->sq[m->to] != 0 || m->ep);
}

static int cheb_dist(int a, int b){
    int df = abs((a & 7) - (b & 7)), dr = abs((a >> 3) - (b >> 3));
    return df > dr ? df : dr;
}

/* Exact variant terminal-axis progression declared in chess.firmware (Three-check checks given & goal-square proximity;
 * zero piece-value tables, zero PSQTs, zero classical material heuristics). */
static int variant_law_eval(const Bd *b){
    const LpChessLaw *w = b ? b->law : NULL;
    if (!w || (!w->checks && !w->goal)) return 0;
    int score = 0;
    if (w->checks) {
        score += ((int)b->checks[0] - (int)b->checks[1]) * 350;
    }
    if (w->goal) {
        int kw = -1, kb = -1;
        for (int s = 0; s < 64; s++) {
            if (b->sq[s] == KING) kw = s;
            else if (b->sq[s] == -KING) kb = s;
        }
        int bdist = 10, wdist = 10;
        for (int g = 0; g < 64; g++) {
            if (!(w->goal & (1ULL << g))) continue;
            if (kw >= 0) { int d = cheb_dist(kw, g); if (d < wdist) wdist = d; }
            if (kb >= 0) { int d = cheb_dist(kb, g); if (d < bdist) bdist = d; }
        }
        if (wdist < 10) score += (6 - wdist) * 140;
        if (bdist < 10) score -= (6 - bdist) * 140;
        if (w->goal_answered) {
            if (kw >= 0) score += (kw >> 3) * 45;
            if (kb >= 0) score -= (kb >> 3) * 45;
        }
    }
    return b->side ? -score : score;
}

enum { TT_SIZE = 1 << 15 };
typedef struct { uint64_t key; int16_t depth, score; uint8_t flag; Mv best; } TTEntry;
enum { TT_EXACT = 1, TT_ALPHA = 2, TT_BETA = 3 };

typedef struct {
    Mv mv;
    int prior;
    int64_t traj;
    int stood;
    double rating;
} RootMove;

/* In-memory 4D substrate trajectory field populated once during root COUPLE (zero per-node DB round trips in search). */
typedef struct {
    lp_id   vids[TRAJ_MAX_LEN];
    double  pts[TRAJ_MAX_LEN * 4];
    int     vlen;
    int     plen;
    int     match_offset;
    double  white_ev;
    double  weight;
    double  anchor_dist;
    int     from_knn;
} TrajCurve;

typedef struct {
    lp_id   id;
    uint8_t used;
    double  w_sum;
    double  ev_w_sum;
    int64_t matches;
} TrajPosEntry;

typedef struct {
    TrajCurve    curves[TRAJ_MAX_CURVES];
    int          ncurves;
    TrajPosEntry pos[TRAJ_POS_CAP];
    int          knn_hits;
    int          exact_hits;
} TrajField;

typedef struct {
    LpChessSearchPolicy pol;
    LpTablebase        *tb;
    const TrajField    *tf;
    double              line_coords[MAX_SEARCH_LINE * 4];
    uint64_t            line_hash[MAX_SEARCH_LINE];
    uint64_t            pos_hash[MAX_SEARCH_LINE];
    const uint64_t     *history_hashes;
    int                 n_history;
    int                 has_line_coords;
    uint64_t            nodes;
    double              start_s;
    int                 aborted;
    TTEntry            *tt;
} SearchCtx;

static void traj_pos_add(TrajField *tf, const lp_id *id, double white_ev, double weight, int64_t matches){
    if (!tf || !id || weight <= 0.0) return;
    uint64_t h = 0;
    memcpy(&h, id->b, sizeof h);
    uint32_t mask = TRAJ_POS_CAP - 1;
    uint32_t slot = (uint32_t)h & mask;
    for (uint32_t step = 0; step < TRAJ_POS_CAP; step++) {
        TrajPosEntry *e = &tf->pos[(slot + step) & mask];
        if (!e->used) {
            e->id = *id;
            e->used = 1;
            e->w_sum = weight;
            e->ev_w_sum = weight * white_ev;
            e->matches = matches;
            return;
        }
        if (lp_id_eq(&e->id, id)) {
            e->w_sum += weight;
            e->ev_w_sum += weight * white_ev;
            e->matches += matches;
            return;
        }
    }
}

static int traj_pos_lookup(const TrajField *tf, const lp_id *id, double *white_ev_out, double *w_out){
    if (!tf || !id) return 0;
    uint64_t h = 0;
    memcpy(&h, id->b, sizeof h);
    uint32_t mask = TRAJ_POS_CAP - 1;
    uint32_t slot = (uint32_t)h & mask;
    for (uint32_t step = 0; step < TRAJ_POS_CAP; step++) {
        const TrajPosEntry *e = &tf->pos[(slot + step) & mask];
        if (!e->used) return 0;
        if (lp_id_eq(&e->id, id)) {
            if (e->w_sum <= 0.0) return 0;
            if (white_ev_out) *white_ev_out = e->ev_w_sum / e->w_sum;
            if (w_out) *w_out = e->w_sum;
            return 1;
        }
    }
    return 0;
}

static void traj_field_add_curve(TrajField *tf, const lp_vertex *vx, size_t total_v, size_t match_k,
                                 double white_rating, double weight, int64_t matches, double anchor_dist, int from_knn){
    if (!tf || !vx || match_k >= total_v || weight <= 0.0) return;
    double white_ev = (white_rating - LP_GLICKO_RATING) * 0.5;
    size_t pos_end = total_v - match_k;
    if (pos_end > (size_t)TRAJ_MAX_LEN) pos_end = (size_t)TRAJ_MAX_LEN;
    if (pos_end < 1u) return;

    double pos_scale = 1.0 / (1.0 + 4.0 * anchor_dist);
    for (size_t j = 0; j < pos_end; j++) {
        traj_pos_add(tf, &vx[match_k + j].id, white_ev, weight * pos_scale, matches);
    }

    size_t slice_start = (match_k >= 2u) ? (match_k - 2u) : 0u;
    int seg_len = (int)(total_v - slice_start);
    if (seg_len > TRAJ_MAX_LEN) seg_len = TRAJ_MAX_LEN;
    if (seg_len < 1) return;

    double rank_score = weight / (1.0 + 4.0 * anchor_dist);
    int dst = -1;
    if (tf->ncurves < TRAJ_MAX_CURVES) {
        dst = tf->ncurves++;
    } else {
        double worst = rank_score;
        for (int i = 0; i < tf->ncurves; i++) {
            double s = tf->curves[i].weight / (1.0 + 4.0 * tf->curves[i].anchor_dist);
            if (s < worst) { worst = s; dst = i; }
        }
    }
    if (dst < 0) return;

    TrajCurve *c = &tf->curves[dst];
    memset(c, 0, sizeof *c);
    c->vlen = seg_len;
    c->match_offset = (int)(match_k - slice_start);
    for (int j = 0; j < seg_len; j++) c->vids[j] = vx[slice_start + (size_t)j].id;
    c->white_ev = white_ev;
    c->weight = weight;
    c->anchor_dist = anchor_dist;
    c->from_knn = from_knn;
}

/* Wave 2B variant-scoped game-altitude trajectory standing probe:
 * One batched GIN set-intersection query (LP_SQL_HOLDERS_WITH_STANDINGS[_SCOPED]) finding attested [P0..Pn] (Standard)
 * or [variant_tag, P0..Pn] (Chess960 / variant) game trajectories containing the consecutive transition
 * pid -> child_ids[i], preventing any cross-variant contamination and capturing curve windows into TrajField. */
static void probe_game_altitude_standings(
    PGconn *pg, const lp_id *pid, int side, int is_std, const lp_id *var_id,
    const lp_id *child_ids, int nm,
    const lp_id *witnesses, int nwitnesses, int scoped,
    double *ev_out, int64_t *matches_out, double *rating_out, uint8_t *has_out,
    TrajField *tf)
{
    if (!pg || !pid || !child_ids || nm <= 0) return;
    if (!is_std && !var_id) return;
    if (scoped && (!witnesses || nwitnesses <= 0)) return;

    int16_t claim_bit = 0;
    Args a = { 0 };
    arg_ids(&a, child_ids, (size_t)nm);
    arg_i64(&a, 24);                     /* fan = top 24 attested game trajectories per candidate move (no hub discard) */
    arg_i16_array(&a, &claim_bit, 1);    /* bits = {LP_KIND_CLAIM} */
    arg_ids(&a, NULL, 0);                /* refuse = {} */
    if (scoped) {
        arg_i16(&a, 0);                  /* endpoint = 0 */
        arg_null(&a);                    /* middle_any = NULL */
        arg_i64(&a, 0);                  /* arity = 0 */
        arg_null(&a);                    /* opposite = NULL */
        arg_ids(&a, witnesses, (size_t)nwitnesses);
    }

    PGresult *q = db_call_try(pg, scoped ? LP_SQL_CLAIMS_EACH_SCOPED : LP_SQL_CLAIMS_EACH_MATCHES, &a, NULL, 0);
    if (!q) { args_free(&a); return; }

    double *wsum = calloc((size_t)nm, sizeof(double));
    double *rsum = calloc((size_t)nm, sizeof(double));
    double side_sign = (side == 0) ? 1.0 : -1.0;

    int nr = PQntuples(q);
    for (int r = 0; r < nr; r++) {
        if (PQgetisnull(q, r, 3)) continue;
        int64_t ord = col_i64(q, r, 0);
        if (ord < 1 || ord > nm) continue;
        int idx = (int)(ord - 1);

        lp_path p = col_path(q, r, 2);
        if (p.n < (is_std ? 2u : 3u) || p.n > 1024u) continue;
        lp_vertex *vx = malloc(sizeof(lp_vertex) * p.n);
        if (!vx) continue;
        lp_path_decode(p, vx, p.n);

        const lp_vertex *board_vx = vx;
        size_t board_n = p.n;
        if (is_std) {
            if (lp_chess_is_variant_tag_id(&vx[0].id)) { free(vx); continue; }
        } else {
            if (!lp_id_eq(&vx[0].id, var_id)) { free(vx); continue; }
            board_vx = vx + 1;
            board_n = p.n - 1u;
        }

        int adjacent = 0;
        size_t match_k = 0;
        for (size_t k = 0; k + 1u < board_n; k++) {
            if (lp_id_eq(&board_vx[k].id, pid) && lp_id_eq(&board_vx[k + 1u].id, &child_ids[idx])) {
                adjacent = 1;
                match_k = k;
                break;
            }
        }
        if (!adjacent) { free(vx); continue; }

        lp_rating rat = col_rating(q, r, 3);
        int64_t m = PQgetisnull(q, r, 6) ? 1 : col_i64(q, r, 6);
        if (m <= 0) m = 1;
        double conf = lp_confidence(&rat, 2.0);
        if (conf <= 0.0) conf = 0.5;
        double w = conf * log1p((double)m);
        wsum[idx] += w;
        rsum[idx] += w * rat.rating;
        matches_out[idx] += m;
        has_out[idx] = 1;

        if (tf) {
            tf->exact_hits++;
            traj_field_add_curve(tf, board_vx, board_n, match_k, rat.rating, w, m, 0.0, 0);
        }
        free(vx);
    }

    for (int i = 0; i < nm; i++) {
        if (has_out[i] && wsum[i] > 0.0) {
            double avg_white_rating = rsum[i] / wsum[i];
            double pov_rating = LP_GLICKO_RATING + side_sign * (avg_white_rating - LP_GLICKO_RATING);
            if (rating_out) rating_out[i] = pov_rating;
            if (ev_out) ev_out[i] = (pov_rating - LP_GLICKO_RATING) * 0.5;
        }
    }

    free(wsum);
    free(rsum);
    PQclear(q);
    args_free(&a);
}

/* Out-of-book & sparse-coverage 4D GiST nomination (LP_SQL_KNN4D -> batched LP_SQL_HOLDERS_WITH_STANDINGS[_SCOPED]):
 * computes exact 4D entity.coord of root in C via tier0.bin, nominates K nearest canonical positions via the 4D GiST
 * index in O(log N) + O(K), and populates TrajField with variant-scoped attested game trajectories & standings. */
static void probe_knn4d_trajectories(
    PGconn *pg, const lp_coord *root_coord, int16_t root_tier, int knn_k,
    int is_std, const lp_id *var_id,
    const lp_id *witnesses, int nwitnesses, int scoped,
    TrajField *tf, uint64_t *db_probes)
{
    if (!pg || !root_coord || !tf || knn_k <= 0) return;
    if (!is_std && !var_id) return;
    if (scoped && (!witnesses || nwitnesses <= 0)) return;

    uint8_t ewkb[64];
    size_t ewkb_len = lp_ewkb_coord(root_coord, ewkb, sizeof ewkb);
    if (!ewkb_len) return;

    int knn_q = knn_k < 24 ? 24 : knn_k;
    Args a = { 0 };
    arg_raw(&a, ewkb, ewkb_len);
    arg_i32(&a, knn_q);
    arg_bool(&a, 0);           /* Euclidean 4D distance in the 4-ball */
    arg_i16(&a, root_tier);    /* min_tier = position tier */
    arg_i16(&a, root_tier);    /* max_tier = position tier (never consume k slots on game-centroid tiers) */
    PGresult *kq = db_call_try(pg, LP_SQL_KNN4D_TIER, &a, NULL, 0);
    args_free(&a);
    if (db_probes) (*db_probes)++;
    if (!kq) return;

    int nk = PQntuples(kq);
    if (nk <= 0) { PQclear(kq); return; }

    lp_id *knn_ids = malloc(sizeof(lp_id) * (size_t)nk);
    double *knn_dist = malloc(sizeof(double) * (size_t)nk);
    int n_use = 0;
    for (int r = 0; r < nk; r++) {
        int16_t t = col_i16(kq, r, 2);
        if (t != root_tier) continue;
        knn_ids[n_use] = *col_id(kq, r, 1);
        double d = col_f64(kq, r, 4);
        knn_dist[n_use] = (isfinite(d) && d >= 0.0) ? d : 1.0;
        n_use++;
    }
    PQclear(kq);
    if (n_use <= 0) { free(knn_ids); free(knn_dist); return; }

    int16_t claim_bit = 0;
    Args ha = { 0 };
    arg_ids(&ha, knn_ids, (size_t)n_use);
    arg_i64(&ha, 8);                     /* top 8 attested game trajectories per 4D neighbor (no hub discard) */
    arg_i16_array(&ha, &claim_bit, 1);   /* bits = {LP_KIND_CLAIM} */
    arg_ids(&ha, NULL, 0);               /* refuse = {} */
    if (scoped) {
        arg_i16(&ha, 0);                 /* endpoint = 0 */
        arg_null(&ha);                   /* middle_any = NULL */
        arg_i64(&ha, 0);                 /* arity = 0 */
        arg_null(&ha);                   /* opposite = NULL */
        arg_ids(&ha, witnesses, (size_t)nwitnesses);
    }

    PGresult *hq = db_call_try(pg, scoped ? LP_SQL_CLAIMS_EACH_SCOPED : LP_SQL_CLAIMS_EACH_MATCHES, &ha, NULL, 0);
    args_free(&ha);
    if (db_probes) (*db_probes)++;
    if (!hq) { free(knn_ids); free(knn_dist); return; }

    int nr = PQntuples(hq);
    for (int r = 0; r < nr; r++) {
        if (PQgetisnull(hq, r, 3)) continue;
        int64_t ord = col_i64(hq, r, 0);
        if (ord < 1 || ord > n_use) continue;
        int idx = (int)(ord - 1);

        lp_path p = col_path(hq, r, 2);
        if (p.n < (is_std ? 2u : 3u) || p.n > 1024u) continue;
        lp_vertex *vx = malloc(sizeof(lp_vertex) * p.n);
        if (!vx) continue;
        lp_path_decode(p, vx, p.n);

        const lp_vertex *board_vx = vx;
        size_t board_n = p.n;
        if (is_std) {
            if (lp_chess_is_variant_tag_id(&vx[0].id)) { free(vx); continue; }
        } else {
            if (!lp_id_eq(&vx[0].id, var_id)) { free(vx); continue; }
            board_vx = vx + 1;
            board_n = p.n - 1u;
        }

        size_t match_k = board_n;
        for (size_t k = 0; k < board_n; k++) {
            if (lp_id_eq(&board_vx[k].id, &knn_ids[idx])) { match_k = k; break; }
        }
        if (match_k >= board_n) { free(vx); continue; }

        lp_rating rat = col_rating(hq, r, 3);
        int64_t m = PQgetisnull(hq, r, 6) ? 1 : col_i64(hq, r, 6);
        if (m <= 0) m = 1;
        double conf = lp_confidence(&rat, 2.0);
        if (conf <= 0.0) conf = 0.5;
        double w = conf * log1p((double)m);
        tf->knn_hits++;
        traj_field_add_curve(tf, board_vx, board_n, match_k, rat.rating, w, m, knn_dist[idx], 1);
        free(vx);
    }

    PQclear(hq);
    free(knn_ids);
    free(knn_dist);
}

/* Batch-unpack real 4D entity.coord for every vertex of every TrajField curve in ONE DB round trip. */
static void traj_field_resolve_coords(PGconn *pg, TrajField *tf, uint64_t *db_probes){
    if (!pg || !tf || tf->ncurves <= 0) return;
    lp_idmap *uniq = lp_idmap_new();
    for (int i = 0; i < tf->ncurves; i++) {
        for (int j = 0; j < tf->curves[i].vlen; j++) {
            lp_idmap_put(uniq, &tf->curves[i].vids[j], NULL);
        }
    }
    size_t nu = lp_idmap_count(uniq);
    if (nu == 0) { lp_idmap_free(uniq); return; }

    double *coords = calloc(nu * 4u, sizeof(double));
    uint8_t *has = calloc(nu, 1);
    coords_of(pg, lp_idmap_keys(uniq), (int)nu, coords, has);
    if (db_probes) (*db_probes)++;

    for (int i = 0; i < tf->ncurves; i++) {
        TrajCurve *c = &tf->curves[i];
        int plen = 0;
        for (int j = 0; j < c->vlen; j++) {
            int64_t idx = lp_idmap_find(uniq, &c->vids[j]);
            if (idx >= 0 && has[idx]) {
                memcpy(c->pts + (size_t)plen * 4u, coords + (size_t)idx * 4u, sizeof(double) * 4u);
                plen++;
            }
        }
        c->plen = plen;
    }

    free(coords);
    free(has);
    lp_idmap_free(uniq);
}

/* Zero-DB-round-trip multi-ply substrate evaluation at any search node or leaf:
 * combines exact O(1) TrajPosHash transposition standing + sub-trajectory 4D Fréchet (lp_frechet4_sub) and
 * 4D entity.coord structural proximity over unpacked real 4D entity.coord curves in TrajField against the live
 * search path ctx->line_coords[0..ply]. */
static int substrate_eval_leaf(const SearchCtx *ctx, const Bd *b, int ply, double *out_conf){
    if (out_conf) *out_conf = 0.0;
    if (!ctx || !ctx->tf || ctx->pol.book_weight <= 0) return 0;
    const TrajField *tf = ctx->tf;
    if (tf->ncurves <= 0 && tf->exact_hits <= 0 && tf->knn_hits <= 0) return 0;

    double w_sum = 0.0;
    double ev_w_sum = 0.0;
    double conf_mass = 0.0;

    lp_id pid;
    lp_chess_id_position(b, &pid);
    double exact_ev = 0.0, exact_w = 0.0;
    if (traj_pos_lookup(tf, &pid, &exact_ev, &exact_w)) {
        double boost = 4.0 * exact_w;
        w_sum += boost;
        ev_w_sum += boost * exact_ev;
        conf_mass += 2.0 * exact_w;
    }

    if (ctx->has_line_coords && tf->ncurves > 0 && ply >= 1) {
        int plen = ply + 1;
        if (plen > TRAJ_MAX_LEN) plen = TRAJ_MAX_LEN;
        int start = (ply + 1) - plen;
        const double *path_pts = ctx->line_coords + (size_t)start * 4u;
        const double *leaf_xyzm = ctx->line_coords + (size_t)ply * 4u;

        for (int i = 0; i < tf->ncurves; i++) {
            const TrajCurve *c = &tf->curves[i];
            if (c->plen < 2) continue;
            size_t ms = 0, me = 0;
            double fd = lp_frechet4_sub(path_pts, (size_t)plen, c->pts, (size_t)c->plen, &ms, &me);
            if (!isfinite(fd) || fd < 0.0) continue;
            double d_end = lp_distance4(leaf_xyzm, c->pts + me * 4u);
            double d_goal = lp_distance4(leaf_xyzm, c->pts + (size_t)(c->plen - 1) * 4u);
            double d_prox = 0.7 * d_end + 0.3 * d_goal;
            double kern = c->weight / (1.0 + 8.0 * fd + 4.0 * d_prox + 2.0 * c->anchor_dist);
            w_sum += kern;
            ev_w_sum += kern * c->white_ev;
            conf_mass += kern;
        }
    }

    if (w_sum <= 0.0) return 0;
    if (out_conf) *out_conf = conf_mass / (conf_mass + 1.0);
    double white_ev = ev_w_sum / w_sum;
    double pov_ev = b->side ? -white_ev : white_ev;
    double fw = ctx->pol.frechet_weight > 0 ? ((double)ctx->pol.frechet_weight / 100.0) : 1.0;
    double scaled = pov_ev * fw * ((double)ctx->pol.book_weight / 100.0);
    if (scaled > 8000.0) scaled = 8000.0;
    if (scaled < -8000.0) scaled = -8000.0;
    return (int)llround(scaled);
}

/* Governed structural form-mask contrast from manifest/banks.tsv Word 1 (chess_white @ 80..103 vs chess_black @ 104..127).
 * Strictly boolean tactical/structural predicates (zero piece-value tables, zero PSQTs). */
static int form_mask_side_score(uint64_t f){
    int s = 0;
    if (f & (1ull << 23)) s += 160; /* material_ahead (pure structural count dominance) */
    if (f & (1ull << 14)) s -= 180; /* hanging_piece (undefended piece en prise) */
    if (f & (1ull << 9))  s += 95;  /* fork */
    if (f & (1ull << 11)) s += 85;  /* skewer */
    if (f & (1ull << 10)) s += 45;  /* pin */
    if (f & (1ull << 12)) s += 50;  /* discovered_attack */
    if (f & (1ull << 7))  s += 120; /* promo_threat */
    if (f & (1ull << 6))  s += 40;  /* passed_pawn */
    if (f & (1ull << 15)) s += 55;  /* back_rank_threat */
    if (f & (1ull << 8))  s += 25;  /* giving_check */
    if (f & (1ull << 13)) s += 35;  /* king_ring_attack */
    if (f & (1ull << 22)) s -= 55;  /* king_exposed */
    if (f & (1ull << 16)) s += 30;  /* center_control */
    if (f & (1ull << 5))  s += 25;  /* pair_bishops */
    if (f & (1ull << 17)) s += 20;  /* open_file_rook */
    if (f & (1ull << 18)) s += 35;  /* seventh_rank_rook */
    if (f & (1ull << 21)) s += 20;  /* connected_rooks */
    if (f & (1ull << 19)) s -= 15;  /* isolated_pawn */
    if (f & (1ull << 20)) s -= 15;  /* doubled_pawn */
    return s;
}

static int form_mask_eval(const Bd *b){
    lp_mask256 fm = lp_chess_board_form_mask(b);
    uint64_t wf = (fm.w[1] >> 16) & 0xFFFFFFull;
    uint64_t bf = (fm.w[1] >> 40) & 0xFFFFFFull;
    int white_cp = form_mask_side_score(wf) - form_mask_side_score(bf);
    return b->side ? -white_cp : white_cp;
}

static int leaf_eval(const SearchCtx *ctx, const Bd *b, int ply){
    int p_idx = ply < MAX_SEARCH_LINE ? ply : MAX_SEARCH_LINE - 1;
    int sub_cp = substrate_eval_leaf(ctx, b, p_idx, NULL);
    int form_cp = form_mask_eval(b);
    int law_cp = variant_law_eval(b);
    int total = sub_cp + form_cp + law_cp;
    if (total > 15000) total = 15000;
    if (total < -15000) total = -15000;
    return total;
}

static int time_or_node_limit(SearchCtx *ctx){
    if (ctx->aborted) return 1;
    if (ctx->pol.max_nodes && ctx->nodes >= ctx->pol.max_nodes) { ctx->aborted = 1; return 1; }
    if (ctx->pol.max_wall_us && (ctx->nodes & 255ULL) == 0) {
        if ((uint64_t)((now() - ctx->start_s) * 1e6) >= ctx->pol.max_wall_us) { ctx->aborted = 1; return 1; }
    }
    return 0;
}

static int piece_rank_ord(int8_t p){
    switch (abs(p)) {
        case PAWN: return 1; case KNIGHT: case BISHOP: return 2;
        case ROOK: return 3; case QUEEN: return 4; case KING: return 5;
        default: return 0;
    }
}

static int move_order_key(const Bd *b, const Mv *m, const Mv *ttm, int prior){
    if (ttm && memcmp(m, ttm, sizeof *m) == 0) return 10000000;
    int k = prior;
    if (m->promo) k += 4000 + piece_rank_ord((int8_t)m->promo) * 100;
    if (is_capture(b, m)) {
        int vic = m->ep ? 1 : piece_rank_ord(b->sq[m->to]);
        int atk = piece_rank_ord(b->sq[m->from]);
        k += 2000 + vic * 100 - atk * 10;
    }
    if (m->drop) k += 1000;
    return k;
}

static void sort_moves(const Bd *b, Mv *moves, const int *priors, int n, const Mv *ttm){
    int keys[LP_CHESS_MOVES];
    for (int i = 0; i < n; i++) keys[i] = move_order_key(b, &moves[i], ttm, priors ? priors[i] : 0);
    for (int i = 1; i < n; i++) {
        Mv mv = moves[i]; int ky = keys[i]; int j = i - 1;
        while (j >= 0 && keys[j] < ky) { moves[j + 1] = moves[j]; keys[j + 1] = keys[j]; j--; }
        moves[j + 1] = mv; keys[j + 1] = ky;
    }
}

static void sort_root_moves(const Bd *b, RootMove *rm, int n){
    int keys[LP_CHESS_MOVES];
    for (int i = 0; i < n; i++) keys[i] = move_order_key(b, &rm[i].mv, NULL, rm[i].prior);
    for (int i = 1; i < n; i++) {
        RootMove cur = rm[i]; int ky = keys[i]; int j = i - 1;
        while (j >= 0 && keys[j] < ky) { rm[j + 1] = rm[j]; keys[j + 1] = keys[j]; j--; }
        rm[j + 1] = cur; keys[j + 1] = ky;
    }
}

static int quiesce(SearchCtx *ctx, const Bd *b, int alpha, int beta, int ply, int qply){
    ctx->nodes++;
    if (time_or_node_limit(ctx)) return 0;

    int term = lp_chess_result(b);
    if (term != LP_CHESS_ON) {
        if (term == LP_CHESS_DRAW) return 0;
        int winner = (term == LP_CHESS_WHITE) ? 0 : 1;
        return (winner == b->side) ? (SCORE_MATE - ply - qply) : -(SCORE_MATE - ply - qply);
    }

    int total_ply = ply + qply;
    if (ctx->has_line_coords && total_ply < MAX_SEARCH_LINE) {
        lp_coord cc;
        if (lp_chess_coord_position(b, &cc, NULL)) lp_coord_xyzm(&cc, ctx->line_coords + (size_t)total_ply * 4u);
    }

    int stand = leaf_eval(ctx, b, total_ply);
    if (qply >= ctx->pol.quiesce_depth) return stand;
    if (stand >= beta) return beta;
    if (stand > alpha) alpha = stand;

    Mv moves[LP_CHESS_MOVES];
    int nm = lp_chess_gen(b, moves);
    sort_moves(b, moves, NULL, nm, NULL);

    for (int i = 0; i < nm; i++) {
        if (!is_capture(b, &moves[i]) && !moves[i].promo) continue;
        Bd next = *b;
        lp_chess_make(&next, &moves[i]);
        int score = -quiesce(ctx, &next, -beta, -alpha, ply, qply + 1);
        if (ctx->aborted) return 0;
        if (score >= beta) return beta;
        if (score > alpha) alpha = score;
    }
    return alpha;
}

static int pvs(SearchCtx *ctx, const Bd *b, int depth, int alpha, int beta, int ply){
    ctx->nodes++;
    if (time_or_node_limit(ctx)) return 0;

    int term = lp_chess_result(b);
    if (term != LP_CHESS_ON) {
        if (term == LP_CHESS_DRAW) return 0;
        int winner = (term == LP_CHESS_WHITE) ? 0 : 1;
        return (winner == b->side) ? (SCORE_MATE - ply) : -(SCORE_MATE - ply);
    }

    uint64_t bhash = board_hash(b);
    int p_idx = ply < MAX_SEARCH_LINE ? ply : MAX_SEARCH_LINE - 1;
    if (ply > 0) {
        for (int i = 0; i < ply && i < MAX_SEARCH_LINE; i++) {
            if (ctx->pos_hash[i] == bhash) return 0; /* 2-fold in search tree -> draw */
        }
        if (ctx->history_hashes && ctx->n_history > 0) {
            for (int i = 0; i < ctx->n_history; i++) {
                if (ctx->history_hashes[i] == bhash) return 0; /* repeat of played game position -> draw */
            }
        }
    }
    if (ply < MAX_SEARCH_LINE) ctx->pos_hash[ply] = bhash;
    if (ply > 0 && ply < MAX_SEARCH_LINE) {
        ctx->line_hash[ply] = splitmix64(ctx->line_hash[ply - 1] ^ (bhash + (uint64_t)ply * 0x9e3779b97f4a7c15ULL));
    }
    if (ctx->has_line_coords && ply < MAX_SEARCH_LINE) {
        lp_coord cc;
        if (lp_chess_coord_position(b, &cc, NULL)) lp_coord_xyzm(&cc, ctx->line_coords + (size_t)ply * 4u);
    }

    if (depth <= 0) return quiesce(ctx, b, alpha, beta, ply, 0);

    if (ctx->tb && ctx->pol.syzygy_pieces > 0 && ply > 0 &&
        (!b->law || (!b->law->drops && !b->law->explodes && !b->law->checks && !b->law->goal && !b->law->unroyal)) &&
        !b->rights[0] && !b->rights[1] && count_pieces(b) <= ctx->pol.syzygy_pieces) {
        int wdl = 0;
        if (lp_tablebase_wdl(ctx->tb, b, &wdl)) {
            if (wdl > 1) return SCORE_MATE - 100 - ply;
            if (wdl < -1) return -(SCORE_MATE - 100 - ply);
            return 0;
        }
    }

    int frechet_active = (ctx->tf && ctx->tf->ncurves > 0 && ctx->pol.book_weight > 0);
    uint64_t key = frechet_active ? splitmix64(bhash ^ ctx->line_hash[p_idx]) : bhash;
    TTEntry *te = &ctx->tt[key & (TT_SIZE - 1)];
    Mv ttm = { 0 }; int has_ttm = 0;
    if (te->key == key && te->flag) {
        ttm = te->best; has_ttm = 1;
        if (te->depth >= depth) {
            if (te->flag == TT_EXACT) return te->score;
            if (te->flag == TT_ALPHA && te->score <= alpha) return alpha;
            if (te->flag == TT_BETA && te->score >= beta) return beta;
        }
    }

    Mv moves[LP_CHESS_MOVES];
    int nm = lp_chess_gen(b, moves);
    if (nm <= 0) {
        return leaf_eval(ctx, b, p_idx);
    }

    /* Zero-DB in-memory ordering from TrajField position table for inner plies. */
    int sub_priors[LP_CHESS_MOVES];
    int *priors_ptr = NULL;
    if (ctx->tf && ply <= 3 && (ctx->tf->exact_hits > 0 || ctx->tf->knn_hits > 0)) {
        double side_sign = (b->side == 0) ? 1.0 : -1.0;
        for (int i = 0; i < nm; i++) {
            Bd nb = *b;
            lp_chess_make(&nb, &moves[i]);
            lp_id cid;
            lp_chess_id_position(&nb, &cid);
            double wev = 0.0, w = 0.0;
            sub_priors[i] = traj_pos_lookup(ctx->tf, &cid, &wev, &w) ? (int)(side_sign * wev * 8.0) : 0;
        }
        priors_ptr = sub_priors;
    }
    sort_moves(b, moves, priors_ptr, nm, has_ttm ? &ttm : NULL);

    int orig_alpha = alpha;
    int best_score = -SCORE_INF;
    Mv best_mv = moves[0];

    for (int i = 0; i < nm; i++) {
        Bd next = *b;
        lp_chess_make(&next, &moves[i]);
        int score;
        if (i == 0) {
            score = -pvs(ctx, &next, depth - 1, -beta, -alpha, ply + 1);
        } else {
            score = -pvs(ctx, &next, depth - 1, -alpha - 1, -alpha, ply + 1);
            if (!ctx->aborted && score > alpha && score < beta)
                score = -pvs(ctx, &next, depth - 1, -beta, -alpha, ply + 1);
        }
        if (ctx->aborted) return 0;
        if (score > best_score) { best_score = score; best_mv = moves[i]; }
        if (score > alpha) alpha = score;
        if (alpha >= beta) break;
    }

    te->key = key;
    te->depth = (int16_t)depth;
    te->score = (int16_t)(best_score > 30000 ? 30000 : best_score < -30000 ? -30000 : best_score);
    te->flag = (best_score <= orig_alpha) ? TT_ALPHA : (best_score >= beta) ? TT_BETA : TT_EXACT;
    te->best = best_mv;
    return best_score;
}

/* Unbiased game-altitude continuation probe via laplace_chess_continuations (GIN posting order, zero rating DESC bias). */
static void probe_unbiased_continuations(
    PGconn *pg, const lp_id *pid, int side, const lp_id *child_ids, int nm,
    double *ev_out, int64_t *matches_out, double *rating_out, uint8_t *has_out)
{
    if (!pg || !pid || !child_ids || nm <= 0) return;
    Args a = { 0 };
    arg_raw(&a, pid->b, sizeof(lp_id));
    arg_ids(&a, child_ids, (size_t)nm);
    arg_i32(&a, 128);
    PGresult *q = db_call_try(pg, LP_SQL_CHESS_CONTINUATIONS, &a, NULL, 0);
    args_free(&a);
    if (!q) return;
    double side_sign = (side == 0) ? 1.0 : -1.0;
    int nr = PQntuples(q);
    for (int r = 0; r < nr; r++) {
        int ord = (int)col_i64(q, r, 0);
        if (ord < 1 || ord > nm) continue;
        int idx = ord - 1;
        int64_t g = col_i64(q, r, 2);
        double avg_white = col_f64(q, r, 3);
        if (g <= 0 || !isfinite(avg_white)) continue;
        double pov_rating = LP_GLICKO_RATING + side_sign * (avg_white - LP_GLICKO_RATING);
        matches_out[idx] = g;
        rating_out[idx] = pov_rating;
        ev_out[idx] = (pov_rating - LP_GLICKO_RATING) * 0.5;
        has_out[idx] = 1;
    }
    PQclear(q);
}

int lp_chess_search(PGconn *pg, const char *fen, const char *variant,
                    const lp_id *witnesses, int nwitnesses, int scoped,
                    const LpChessSearchPolicy *policy_override, LpChessSearchResult *out){
    return lp_chess_search_with_history(pg, fen, variant, witnesses, nwitnesses, scoped, NULL, 0, policy_override, out);
}

int lp_chess_search_with_history(PGconn *pg, const char *fen, const char *variant,
                                 const lp_id *witnesses, int nwitnesses, int scoped,
                                 const uint64_t *history_hashes, int n_history,
                                 const LpChessSearchPolicy *policy_override, LpChessSearchResult *out){
    if (!fen || !*fen || !out) return 2;
    memset(out, 0, sizeof *out);
    double t0 = now();

    LpChessSearchPolicy pol = policy_override ? *policy_override : lp_chess_search_policy();
    if (pol.max_depth <= 0) pol.max_depth = 6;
    if (pol.eval_scale < 0.0) pol.eval_scale = 0.0;
    if (pol.book_weight > 0) {
        if (pol.knn_k <= 0) pol.knn_k = 12;
        if (pol.frechet_weight <= 0) pol.frechet_weight = 100;
    }

    const LpChessLaw *law = lp_chess_law_named(variant, variant ? strlen(variant) : 0);
    if (!law) return 2;
    int is_std = lp_chess_is_standard_law(law);
    lp_id var_id = { { 0 } };
    int has_var_id = (!is_std) ? lp_chess_variant_tag_id(law, &var_id) : 0;

    Bd root;
    if (!lp_chess_board_law_fen(&root, fen, strlen(fen), law)) return 2;
    lp_chess_id_position(&root, &out->position_id);

    if (lp_chess_result(&root) != LP_CHESS_ON) return 1;

    Mv legal[LP_CHESS_MOVES];
    int nm = lp_chess_gen(&root, legal);
    if (nm <= 0) return 1;

    /* Root Syzygy tablebase check when law & piece count qualify. */
    LpTablebase *tb = (pol.syzygy_pieces > 0) ? lp_tablebase_shared() : NULL;
    if (tb && (!law->drops && !law->explodes && !law->checks && !law->goal && !law->unroyal) &&
        !root.rights[0] && !root.rights[1] && count_pieces(&root) <= pol.syzygy_pieces) {
        LpTbRanked ranked[256];
        int nr = lp_tablebase_rank(tb, &root, ranked, 256);
        int wdl = 0;
        if (nr > 0 && lp_tablebase_wdl(tb, &root, &wdl)) {
            Mv bm = ranked[0].move;
            Bd nb = root; lp_chess_make(&nb, &bm);
            lp_chess_move_uci(&bm, &root, out->best_uci);
            lp_chess_san_of(&root, &bm, legal, nm, 1, out->best_san);
            lp_chess_id_move(&root, &bm, &out->move_id);
            lp_chess_id_position(&nb, &out->next_position_id);
            if (!is_std && has_var_id) {
                lp_id c3[3] = { var_id, out->position_id, out->next_position_id };
                lp_id_compose(c3, 3, &out->claim_id);
            } else {
                lp_id c2[2] = { out->position_id, out->next_position_id };
                lp_id_compose(c2, 2, &out->claim_id);
            }
            out->syzygy_wdl = wdl;
            out->from_syzygy = 1;
            out->score_cp = wdl > 0 ? 10000 - ranked[0].dtz : wdl < 0 ? -10000 - ranked[0].dtz : 0;
            out->depth_reached = 0;
            out->nodes_searched = 1;
            out->wall_us = (uint64_t)((now() - t0) * 1e6);
            snprintf(out->source, sizeof out->source, "syzygy");
            return 0;
        }
    }

    RootMove rm[LP_CHESS_MOVES];
    for (int i = 0; i < nm; i++) {
        rm[i] = (RootMove){ .mv = legal[i], .prior = 0, .traj = 0, .stood = 0, .rating = 0.0 };
    }

    lp_coord root_coord = { { 0, 0, 0, 0 } };
    int16_t root_tier = 4;
    double root_xyzm[4] = { 0, 0, 0, 0 };
    int has_root_coord = lp_chess_coord_position(&root, &root_coord, &root_tier);
    if (has_root_coord) lp_coord_xyzm(&root_coord, root_xyzm);

    TrajField *tf = calloc(1, sizeof(TrajField));

    /* Bounded batched root COUPLE probes (fail-closed on empty scoped witness sets; zero DB round trips in search). */
    if (pg && pol.book_weight > 0 && (is_std || has_var_id) && !(scoped && (!witnesses || nwitnesses <= 0))) {
        lp_id *child_ids = malloc(sizeof(lp_id) * (size_t)nm);
        double *child_xyzm = calloc((size_t)nm * 4u, sizeof(double));
        uint8_t *child_has_c = calloc((size_t)nm, 1);
        for (int i = 0; i < nm; i++) {
            Bd nb = root;
            lp_chess_make(&nb, &rm[i].mv);
            lp_chess_id_position(&nb, &child_ids[i]);
            lp_coord cc;
            if (lp_chess_coord_position(&nb, &cc, NULL)) {
                lp_coord_xyzm(&cc, child_xyzm + (size_t)i * 4u);
                child_has_c[i] = 1;
            }
        }

        /* Probe 1: Unbiased game-altitude continuations (Standard unscoped) or variant-scoped trajectory standings */
        double *alt_ev = calloc((size_t)nm, sizeof(double));
        double *pov_rats = calloc((size_t)nm, sizeof(double));
        int64_t *matches = calloc((size_t)nm, sizeof(int64_t));
        uint8_t *has = calloc((size_t)nm, 1);
        if (is_std && !scoped) {
            probe_unbiased_continuations(pg, &out->position_id, root.side, child_ids, nm,
                                         alt_ev, matches, pov_rats, has);
            out->db_probes++;
        } else {
            probe_game_altitude_standings(pg, &out->position_id, root.side, is_std, has_var_id ? &var_id : NULL,
                                          child_ids, nm,
                                          witnesses, nwitnesses, scoped,
                                          alt_ev, matches, pov_rats, has, tf);
            out->db_probes++;
        }

        int covered_moves = 0;
        for (int i = 0; i < nm; i++) {
            if (has[i] && matches[i] > 0) {
                covered_moves++;
                rm[i].traj += matches[i];
            }
        }

        /* Probe 2: FORWARD_SUFFIX(_SCOPED) only when game-altitude claims leave moves sparse (avoids redundant P0 mega-hub scan) */
        int target_cov = nm < 4 ? nm : 4;
        if (covered_moves < target_cov) {
            Args a = { 0 };
            if (is_std) {
                arg_ids(&a, &out->position_id, 1);
            } else {
                lp_id pfx2[2] = { var_id, out->position_id };
                arg_ids(&a, pfx2, 2);
            }
            arg_i64(&a, 256);
            if (scoped) arg_ids(&a, witnesses, (size_t)nwitnesses);
            PGresult *q = db_call_try(pg, scoped ? LP_SQL_FORWARD_SUFFIX_SCOPED : LP_SQL_FORWARD_SUFFIX, &a, NULL, 0);
            if (q) {
                int nr = PQntuples(q);
                for (int r = 0; r < nr; r++) {
                    const lp_id *nid = col_id(q, r, 2);
                    int64_t times = col_i64(q, r, 3);
                    if (times <= 0) continue;
                    for (int i = 0; i < nm; i++) {
                        if (lp_id_eq(nid, &child_ids[i])) {
                            if (!is_std || !has[i]) rm[i].traj += times;
                            break;
                        }
                    }
                }
                PQclear(q);
            }
            args_free(&a);
            out->db_probes++;
        }

        /* Probe 3: Out-of-book / sparse-coverage 4D GiST KNN4D nomination + variant-scoped game trajectories */
        if (has_root_coord && pol.knn_k > 0 && covered_moves < target_cov) {
            probe_knn4d_trajectories(pg, &root_coord, root_tier, pol.knn_k,
                                     is_std, has_var_id ? &var_id : NULL,
                                     witnesses, nwitnesses, scoped, tf, &out->db_probes);
        }

        /* Probe 4: ONE batched coords_of unpacking real 4D entity.coord curves for all TrajField trajectories */
        if (tf->ncurves > 0) {
            traj_field_resolve_coords(pg, tf, &out->db_probes);
        }

        double bw = (double)pol.book_weight / 100.0;
        double fw = (double)pol.frechet_weight / 100.0;
        double side_sign = (root.side == 0) ? 1.0 : -1.0;

        for (int i = 0; i < nm; i++) {
            double ev = 0.0;
            if (has[i] && matches[i] > 0) {
                rm[i].stood = 1;
                rm[i].rating = pov_rats[i];
                ev += alt_ev[i];
            }
            if (rm[i].traj > 0) {
                ev += log1p((double)rm[i].traj) * 18.0;
            }
            /* Direct TrajPosHash hit (covers transpositions & kNN-nominated continuations) */
            double pos_wev = 0.0, pos_w = 0.0;
            if (!rm[i].stood && traj_pos_lookup(tf, &child_ids[i], &pos_wev, &pos_w)) {
                ev += side_sign * pos_wev * 0.6;
            }
            /* 4D sub-trajectory Fréchet + entity.coord structural proximity over unpacked trajectories */
            if (has_root_coord && child_has_c[i] && tf->ncurves > 0 && (fw > 0.0 || pol.eval_scale > 0.0)) {
                double step_c[8];
                const double *c_xyzm = child_xyzm + (size_t)i * 4u;
                memcpy(step_c, root_xyzm, sizeof(double) * 4u);
                memcpy(step_c + 4, c_xyzm, sizeof(double) * 4u);
                double w_sum = 0.0, ev_w_sum = 0.0;
                for (int ci = 0; ci < tf->ncurves; ci++) {
                    const TrajCurve *c = &tf->curves[ci];
                    if (c->plen < 2) continue;
                    size_t ms = 0, me = 0;
                    double fd = lp_frechet4_sub(step_c, 2u, c->pts, (size_t)c->plen, &ms, &me);
                    if (!isfinite(fd) || fd < 0.0) continue;
                    size_t sub_len = (me >= ms) ? (me - ms + 1u) : 1u;
                    size_t dtw_steps = 0;
                    double dd = lp_dtw4(step_c, 2u, c->pts + ms * 4u, sub_len, &dtw_steps);
                    double dtw_avg = (dtw_steps > 0 && isfinite(dd) && dd >= 0.0) ? (dd / (double)dtw_steps) : fd;
                    double d_end = lp_distance4(c_xyzm, c->pts + me * 4u);
                    double d_goal = lp_distance4(c_xyzm, c->pts + (size_t)(c->plen - 1) * 4u);
                    double d_prox = 0.7 * d_end + 0.3 * d_goal;
                    double kern = c->weight / (1.0 + 8.0 * fd + 4.0 * dtw_avg + 4.0 * d_prox + 2.0 * c->anchor_dist);
                    w_sum += kern;
                    ev_w_sum += kern * c->white_ev;
                }
                if (w_sum > 0.0) {
                    double eff_fw = fw > 0.0 ? fw : pol.eval_scale;
                    ev += side_sign * (ev_w_sum / w_sum) * eff_fw;
                }
            }
            rm[i].prior = (int)llround(ev * bw);
        }

        free(child_ids); free(child_xyzm); free(child_has_c);
        free(alt_ev); free(pov_rats); free(matches); free(has);
    }

    SearchCtx ctx = {
        .pol = pol, .tb = tb, .tf = tf,
        .history_hashes = history_hashes,
        .n_history = n_history,
        .has_line_coords = has_root_coord,
        .nodes = 0, .start_s = t0, .aborted = 0,
        .tt = calloc(TT_SIZE, sizeof(TTEntry))
    };
    uint64_t rhash = board_hash(&root);
    ctx.pos_hash[0] = rhash;
    ctx.line_hash[0] = rhash;
    if (has_root_coord) memcpy(ctx.line_coords, root_xyzm, sizeof(double) * 4u);

    RootMove best_root = rm[0];
    int best_score = 0;
    int depth_done = 0;

    sort_root_moves(&root, rm, nm);

    for (int d = 1; d <= pol.max_depth; d++) {
        int alpha = -SCORE_INF, beta = SCORE_INF;
        int cur_best = -SCORE_INF;
        int cur_idx = 0;
        for (int i = 0; i < nm; i++) {
            Bd next = root;
            lp_chess_make(&next, &rm[i].mv);
            int pr = rm[i].prior;
            int adj_alpha = alpha > -SCORE_INF + 5000 ? alpha - pr : -SCORE_INF;
            int adj_beta  = beta  <  SCORE_INF - 5000 ? beta  - pr :  SCORE_INF;
            int raw;
            if (i == 0) {
                raw = -pvs(&ctx, &next, d - 1, -adj_beta, -adj_alpha, 1);
            } else {
                raw = -pvs(&ctx, &next, d - 1, -adj_alpha - 1, -adj_alpha, 1);
                if (!ctx.aborted && raw > adj_alpha && raw < adj_beta)
                    raw = -pvs(&ctx, &next, d - 1, -adj_beta, -adj_alpha, 1);
            }
            if (ctx.aborted) break;
            int sc = raw + pr;
            if (sc > cur_best) { cur_best = sc; cur_idx = i; }
            if (sc > alpha) alpha = sc;
        }
        if (ctx.aborted) break;
        best_root = rm[cur_idx];
        best_score = cur_best;
        depth_done = d;
        if (cur_idx > 0) {
            RootMove tmp = rm[0]; rm[0] = rm[cur_idx]; rm[cur_idx] = tmp;
        }
        if (abs(best_score) >= SCORE_MATE - 100) break;
    }

    int knn_hits = tf ? tf->knn_hits : 0;
    int traj_curves = tf ? tf->ncurves : 0;
    free(tf);
    free(ctx.tt);

    Bd nb = root; lp_chess_make(&nb, &best_root.mv);
    lp_chess_move_uci(&best_root.mv, &root, out->best_uci);
    lp_chess_san_of(&root, &best_root.mv, legal, nm, 1, out->best_san);
    lp_chess_id_move(&root, &best_root.mv, &out->move_id);
    lp_chess_id_position(&nb, &out->next_position_id);
    if (!is_std && has_var_id) {
        lp_id c3[3] = { var_id, out->position_id, out->next_position_id };
        lp_id_compose(c3, 3, &out->claim_id);
    } else {
        lp_id c2[2] = { out->position_id, out->next_position_id };
        lp_id_compose(c2, 2, &out->claim_id);
    }
    out->score_cp = best_score;
    out->depth_reached = depth_done;
    out->nodes_searched = ctx.nodes;
    out->wall_us = (uint64_t)((now() - t0) * 1e6);
    out->knn_hits = knn_hits;
    out->traj_curves = traj_curves;

    if (best_root.traj > 0 || (best_root.stood && traj_curves > 0)) {
        out->from_book = 1;
        snprintf(out->source, sizeof out->source, "trajectory+frechet");
    } else if (knn_hits > 0 && traj_curves > 0) {
        out->from_book = 0;
        snprintf(out->source, sizeof out->source, "knn4d+frechet");
    } else if (best_root.stood && best_root.rating >= 1500.0) {
        out->from_book = 1;
        snprintf(out->source, sizeof out->source, "book+search");
    } else {
        out->from_book = 0;
        snprintf(out->source, sizeof out->source, depth_done > 0 ? "search" : "legal");
    }
    return 0;
}
