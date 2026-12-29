/* Pure 4D substrate chess search inside Forward (Sequence 27.6 & 27.8, Conflicts C5 & K2):
 * legal gen + Syzygy tablebases + batched root COUPLE (FORWARD_SUFFIX + game-altitude [P0..Pn] GIN standings +
 * out-of-book 4D GiST KNN4D nomination + unpacked 4D entity.coord Fréchet/DTW trajectory field) + zero-DB-round-trip
 * multi-ply lookahead over TrajField and exact variant laws (zero classical MAT[7] / PSQT heuristics). */
#include "chess_search.h"
#include "chess_tablebase.h"
#include "traj_field.h"
#include "laplace/os.h"
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

enum {
    SCORE_INF = 300000,
    SCORE_MATE = 200000,
    MAX_SEARCH_LINE = LP_CHESS_SEARCH_DEPTH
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

int lp_chess_apply_uci(Bd *b, const char *uci){
    if(!uci || !b || lp_chess_result(b)!=LP_CHESS_ON)return 0;
    Mv all[LP_CHESS_MOVES];
    int na = lp_chess_gen(b, all);
    for (int i = 0; i < na; i++) {
        char cand[8];
        if (lp_chess_move_uci(&all[i], b, cand) == 0 && !strcmp(cand, uci)) {
            lp_chess_make(b, &all[i]);
            return 1;
        }
    }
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
 * weights strictly read from LpChessSearchPolicy loaded from chess.firmware). */
static int variant_law_eval(const LpChessSearchPolicy *pol, const Bd *b){
    const LpChessLaw *w = b ? b->law : NULL;
    if (!pol || !w || (!w->checks && !w->goal)) return 0;
    int score = 0;
    if (w->checks && pol->law_check_cp) {
        score += ((int)b->checks[0] - (int)b->checks[1]) * pol->law_check_cp;
    }
    if (w->goal && (pol->law_goal_cp || pol->law_race_cp)) {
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
        if (wdist < 10) score += (6 - wdist) * pol->law_goal_cp;
        if (bdist < 10) score -= (6 - bdist) * pol->law_goal_cp;
        if (w->goal_answered && pol->law_race_cp) {
            if (kw >= 0) score += (kw >> 3) * pol->law_race_cp;
            if (kb >= 0) score -= (kb >> 3) * pol->law_race_cp;
        }
    }
    return b->side ? -score : score;
}

enum { TT_SIZE = 1 << 15 };
typedef struct { uint64_t key; int32_t score; int16_t depth; uint8_t flag; Mv best; } TTEntry;
enum { TT_EXACT = 1, TT_ALPHA = 2, TT_BETA = 3 };

typedef struct {
    Mv mv;
    int prior;
    int64_t traj;
    int stood;
    double rating;
} RootMove;

typedef struct {
    LpChessSearchPolicy pol;
    LpTablebase        *tb;
    const LpTrajField  *tf;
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
    Mv                  pv[MAX_SEARCH_LINE][MAX_SEARCH_LINE];
    int                 lengths[MAX_SEARCH_LINE+1];
} SearchCtx;

static void chess_traj_add_curve(LpTrajField *tf, const lp_vertex *vx, size_t total_v, size_t match_k,
                                 double white_rating, double weight, int64_t matches, double anchor_dist, int from_knn){
    double white_ev = (white_rating - LP_GLICKO_RATING) * 0.5;
    lp_traj_field_add_curve(tf, vx, total_v, match_k, white_ev, weight, matches, anchor_dist, from_knn);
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
    LpTrajField *tf, int32_t curve_fan)
{
    if (!pg || !pid || !child_ids || nm <= 0) return;
    if (!is_std && !var_id) return;
    if (scoped && (!witnesses || nwitnesses <= 0)) return;

    int16_t claim_bit = 0;
    Args a = { 0 };
    arg_ids(&a, child_ids, (size_t)nm);
    arg_i64(&a, curve_fan);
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
        if (matches_out) matches_out[idx] += m;
        if (has_out) has_out[idx] = 1;

        if (tf) {
            tf->exact_hits++;
            chess_traj_add_curve(tf, board_vx, board_n, match_k, rat.rating, w, m, 0.0, 0);
        }
        free(vx);
    }

    for (int i = 0; i < nm; i++) {
        if ((!has_out || has_out[i]) && wsum[i] > 0.0) {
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
    LpTrajField *tf, uint64_t *db_probes)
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
        chess_traj_add_curve(tf, board_vx, board_n, match_k, rat.rating, w, m, knn_dist[idx], 1);
        free(vx);
    }

    PQclear(hq);
    free(knn_ids);
    free(knn_dist);
}

/* Zero-DB-round-trip multi-ply substrate evaluation at any search node or leaf:
 * combines exact O(1) LpTrajField state lookup + unified sub-trajectory 4D Fréchet/DTW
 * over unpacked real 4D entity.coord curves against the live search path ctx->line_coords[0..ply]. */
static int substrate_eval_leaf(const SearchCtx *ctx, const Bd *b, int ply, double *out_conf){
    if (out_conf) *out_conf = 0.0;
    if (!ctx || !ctx->tf || ctx->pol.book_weight <= 0) return 0;
    const LpTrajField *tf = ctx->tf;
    if (tf->ncurves <= 0 && tf->exact_hits <= 0 && tf->knn_hits <= 0) return 0;

    double w_sum = 0.0;
    double ev_w_sum = 0.0;
    double conf_mass = 0.0;

    lp_id pid;
    lp_chess_id_position(b, &pid);
    double exact_ev = 0.0, exact_w = 0.0;
    if (lp_traj_field_lookup_state(tf, &pid, &exact_ev, &exact_w)) {
        double boost = 4.0 * exact_w;
        w_sum += boost;
        ev_w_sum += boost * exact_ev;
        conf_mass += 2.0 * exact_w;
    }

    if (ctx->has_line_coords && tf->ncurves > 0 && ply >= 1) {
        int plen = ply + 1;
        if (plen > LP_TRAJ_MAX_LEN) plen = LP_TRAJ_MAX_LEN;
        int start = (ply + 1) - plen;
        const double *path_pts = ctx->line_coords + (size_t)start * 4u;
        double c_val = 0.0, c_w = 0.0;
        if (lp_traj_field_score_curve(tf, path_pts, (size_t)plen, 1, &c_val, &c_w)) {
            w_sum += c_w;
            ev_w_sum += c_w * c_val;
            conf_mass += c_w;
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

static int leaf_eval(const SearchCtx *ctx, const Bd *b, int ply){
    int p_idx = ply < MAX_SEARCH_LINE ? ply : MAX_SEARCH_LINE - 1;
    int sub_cp = substrate_eval_leaf(ctx, b, p_idx, NULL);
    int law_cp = variant_law_eval(&ctx->pol, b);
    int total = sub_cp + law_cp;
    if (total > 15000) total = 15000;
    if (total < -15000) total = -15000;
    return total;
}

static int time_or_node_limit(SearchCtx *ctx){
    if (ctx->aborted) return 1;
    if (ctx->pol.cancelled && ctx->pol.cancelled(ctx->pol.cancel_context)) {
        ctx->aborted=1;
        return 1;
    }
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
    /* PVS already charged this position at the quiescence boundary.
     * Only a recursive tactical successor consumes a new node. */
    if(qply){
        if(time_or_node_limit(ctx))return 0;
        ctx->nodes++;
    }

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

static void record_line(SearchCtx *ctx,int ply,Mv m){
    if(ply>=MAX_SEARCH_LINE)return;
    int n=ctx->lengths[ply+1];
    ctx->pv[ply][0]=m;
    if(n)memcpy(ctx->pv[ply]+1,ctx->pv[ply+1],(size_t)n*sizeof m);
    ctx->lengths[ply]=1+n;
}

static int pvs(SearchCtx *ctx, const Bd *b, int depth, int alpha, int beta, int ply){
    if(ply<=MAX_SEARCH_LINE)ctx->lengths[ply]=0;
    if(time_or_node_limit(ctx))return 0;
    ctx->nodes++;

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
            if (te->flag == TT_EXACT) {
                if(ply<MAX_SEARCH_LINE){ctx->pv[ply][0]=te->best;ctx->lengths[ply]=1;}
                return te->score;
            }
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
            sub_priors[i] = lp_traj_field_lookup_state(ctx->tf, &cid, &wev, &w) ? (int)(side_sign * wev * 8.0) : 0;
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
        if (score > best_score) { best_score = score; best_mv = moves[i]; record_line(ctx,ply,moves[i]); }
        if (score > alpha) alpha = score;
        if (alpha >= beta) break;
    }

    te->key = key;
    te->depth = (int16_t)depth;
    te->score = best_score;
    te->flag = (best_score <= orig_alpha) ? TT_ALPHA : (best_score >= beta) ? TT_BETA : TT_EXACT;
    te->best = best_mv;
    return best_score;
}

/* Match in logical positions, with repeated board runs expanded only in
 * the window consumed by the trajectory field. */
static bool add_continuation_curve(LpTrajField *tf, lp_path p, const lp_id *parent,
                                   const lp_id *child, lp_rating rating, int64_t matches,const lp_id *variant){
    if (p.n<2 || matches<=0) return false;
    lp_id first=lp_path_id(p,0);
    if (variant ? !lp_id_eq(&first,variant) : lp_chess_is_variant_tag_id(&first)) return false;
    lp_vertex window[LP_TRAJ_MAX_LEN+2]={0};
    size_t used=0,match=0;
    bool found=false;
    for (size_t k=variant?1:0;k<p.n && used<sizeof window/sizeof *window;k++) {
        lp_id v=lp_path_id(p,k);
        uint32_t run=lp_path_run(p,k);
        for (uint32_t j=0;j<run && used<sizeof window/sizeof *window;j++) {
            if (!found && used && lp_id_eq(&window[used-1].id,parent) && lp_id_eq(&v,child)) {
                found=true;
                match=used-1;
            }
            if (!found && used==3) {
                window[0]=window[1];
                window[1]=window[2];
                used=2;
            }
            window[used++].id=v;
        }
    }
    if (!found) return false;
    double conf=lp_confidence(&rating,2.0);
    double weight=(conf>0.0 ? conf : 0.5)*log1p((double)matches);
    tf->exact_hits++;
    chess_traj_add_curve(tf,window,used,match,rating.rating,weight,matches,0.0,0);
    return true;
}

/* All legal children are scoped together before the per-child cap. */
PGresult *lp_chess_continuation_rows(PGconn *pg,const lp_id *pid,const lp_id *child_ids,int nm,
    const lp_id *variant,int32_t cap,int32_t curve_fan,char *error,size_t errsz){
    if(!pg || !pid || !child_ids || nm<=0 || cap<1 || curve_fan<0)return NULL;
    const lp_id *tags=NULL;
    int ntags=variant?0:lp_chess_variant_tags(&tags);
    if (!variant && ntags<=0) return NULL;
    const uint8_t **ptrs=malloc((size_t)nm*sizeof *ptrs);
    size_t *lens=malloc((size_t)nm*sizeof *lens);
    if (!ptrs || !lens) { free(ptrs); free(lens); return NULL; }
    for (int i = 0; i < nm; i++) {
        ptrs[i] = child_ids[i].b;
        lens[i] = sizeof(lp_id);
    }
    Args a = { 0 };
    arg_raw(&a, pid->b, sizeof(lp_id));
    arg_bytea_array(&a, ptrs, lens, (size_t)nm);
    arg_i32(&a,cap);
    if(curve_fan)arg_i32(&a,curve_fan);
    arg_ids(&a,tags,(size_t)ntags);
    free(ptrs);
    free(lens);
    if(variant)arg_id(&a,variant);
    else if(!curve_fan)arg_null(&a);
    PGresult *q=db_call_try(pg,!curve_fan?LP_SQL_CHESS_MOVE_STANDINGS:
        variant?LP_SQL_CHESS_VARIANT_CURVES:LP_SQL_CHESS_CONTINUATION_CURVES,&a,error,errsz);
    args_free(&a);
    return q;
}

void lp_chess_transition_id(const lp_id *variant,const lp_id *start,const lp_id *next,lp_id *claim){
    lp_id ids[3]={{{0}},*start,*next};
    if(variant)ids[0]=*variant;
    lp_id_compose(ids+(variant?0:1),variant?3:2,claim);
}

/* The move standing requires every contributing trajectory. A failed
 * database read cannot be interpreted as an unsupported move. */
static bool probe_continuations(
    PGconn *pg, const lp_id *pid, int side, const lp_id *child_ids, int nm,
    double *ev_out, int64_t *matches_out, double *rating_out, uint8_t *has_out,
    LpTrajField *tf, int32_t cap, int32_t curve_fan,const lp_id *variant)
{
    if (!pg || !pid || !child_ids || nm<=0 || !tf) return false;
    PGresult *q=lp_chess_continuation_rows(pg,pid,child_ids,nm,variant,cap,curve_fan,NULL,0);
    if (!q) return false;
    double side_sign = (side == 0) ? 1.0 : -1.0;
    int nr = PQntuples(q);
    for (int r = 0; r < nr; r++) {
        int ord = col_i32(q, r, 0);
        if (ord < 1 || ord > nm || PQgetlength(q,r,1)!=sizeof(lp_id) ||
            memcmp(PQgetvalue(q,r,1),child_ids[ord-1].b,sizeof(lp_id))) {
            PQclear(q);
            return false;
        }
        int idx = ord - 1;
        int64_t g = col_i64(q, r, 2);
        double avg_white = col_f64(q, r, 3);
        if (g<=0 || !isfinite(avg_white) || !add_continuation_curve(tf,col_path(q,r,4),pid,
                child_ids+idx,col_rating(q,r,5),col_i64(q,r,8),variant)) {
            PQclear(q);
            return false;
        }
        /* Every elected trajectory carries the same full aggregate. */
        if (has_out[idx]) continue;
        double pov_rating = LP_GLICKO_RATING + side_sign * (avg_white - LP_GLICKO_RATING);
        matches_out[idx] = g;
        rating_out[idx] = pov_rating;
        ev_out[idx] = (pov_rating - LP_GLICKO_RATING) * 0.5;
        has_out[idx] = 1;
    }
    PQclear(q);
    return true;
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
    if (!isfinite(pol.temperature) || pol.temperature<0.0 || pol.max_depth<=0 ||
        pol.max_depth>MAX_SEARCH_LINE || pol.quiesce_depth<0 || pol.quiesce_depth>MAX_SEARCH_LINE)return 2;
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

    if(!is_std && !has_var_id)return 2;
    Bd root;
    if (!lp_chess_board_law_fen(&root, fen, strlen(fen), law)) return 2;
    /* A legal standard root cannot have left the previous mover in check.
     * Do not feed king captures to a tablebase or trajectory probe. */
    if (is_std && lp_chess_in_check(&root, !root.side)) return 2;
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
            out->npv=1;
            memcpy(out->pv[0],out->best_uci,sizeof out->best_uci);
            lp_chess_san_of(&root, &bm, legal, nm, 1, out->best_san);
            lp_chess_id_move(&root, &bm, &out->move_id);
            lp_chess_id_position(&nb, &out->next_position_id);
            lp_chess_transition_id(has_var_id?&var_id:NULL,&out->position_id,&out->next_position_id,&out->claim_id);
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

    LpTrajField *tf = lp_traj_field_new();
    if(!tf)return 3;

    /* Bounded batched root COUPLE probes (fail-closed on empty scoped witness sets; zero DB round trips in search). */
    if (pg && pol.book_weight > 0 && (is_std || has_var_id) && !(scoped && (!witnesses || nwitnesses <= 0))) {
        int32_t cap,curve_fan;
        if (!lp_chess_trajectory_limits(&cap,&curve_fan)) {
            fputs("chess: positive trajectory_cap and curve_fan are required in search firmware\n",stderr);
            lp_traj_field_free(tf);
            return 2;
        }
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

        /* Probe 1: Complete game-altitude continuations (Standard unscoped) or variant-scoped trajectory standings */
        double *alt_ev = calloc((size_t)nm, sizeof(double));
        double *pov_rats = calloc((size_t)nm, sizeof(double));
        int64_t *matches = calloc((size_t)nm, sizeof(int64_t));
        uint8_t *has = calloc((size_t)nm, 1);
        out->db_probes++;
        if (!scoped) {
            if (!probe_continuations(pg,&out->position_id,root.side,child_ids,nm,
                                     alt_ev,matches,pov_rats,has,tf,cap,curve_fan,has_var_id?&var_id:NULL)) {
                free(child_ids); free(child_xyzm); free(child_has_c);
                free(alt_ev); free(pov_rats); free(matches); free(has);
                lp_traj_field_free(tf);
                return 3;
            }
        } else {
            probe_game_altitude_standings(pg, &out->position_id, root.side, is_std, has_var_id ? &var_id : NULL,
                                          child_ids, nm,
                                          witnesses, nwitnesses, scoped,
                                          alt_ev, matches, pov_rats, has, tf, curve_fan);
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
            lp_traj_field_resolve_coords(pg, tf, &out->db_probes);
        }

        double bw = (double)pol.book_weight / 100.0;
        double fw = (double)pol.frechet_weight / 100.0;
        double side_sign = (root.side == 0) ? 1.0 : -1.0;

        for (int i = 0; !pol.prepare_only && i < nm; i++) {
            double ev = 0.0;
            if (has[i] && matches[i] > 0) {
                rm[i].stood = 1;
                rm[i].rating = pov_rats[i];
                ev += alt_ev[i];
            }
            if (rm[i].traj > 0) {
                ev += log1p((double)rm[i].traj) * 18.0;
            }
            /* Direct LpTrajField state hit (covers transpositions & kNN-nominated continuations) */
            double pos_wev = 0.0, pos_w = 0.0;
            if (!rm[i].stood && lp_traj_field_lookup_state(tf, &child_ids[i], &pos_wev, &pos_w)) {
                ev += side_sign * pos_wev * 0.6;
            }
            /* Unified 4D sub-trajectory Fréchet + DTW + entity.coord proximity over unpacked trajectories */
            if (has_root_coord && child_has_c[i] && tf->ncurves > 0 && (fw > 0.0 || pol.eval_scale > 0.0)) {
                double step_c[8];
                memcpy(step_c, root_xyzm, sizeof(double) * 4u);
                memcpy(step_c + 4, child_xyzm + (size_t)i * 4u, sizeof(double) * 4u);
                double c_val = 0.0, c_w = 0.0;
                if (lp_traj_field_score_curve(tf, step_c, 2u, 1, &c_val, &c_w)) {
                    double eff_fw = fw > 0.0 ? fw : pol.eval_scale;
                    ev += side_sign * c_val * eff_fw;
                }
            }
            rm[i].prior = (int)llround(ev * bw);
        }

        free(child_ids); free(child_xyzm); free(child_has_c);
        free(alt_ev); free(pov_rats); free(matches); free(has);
    }

    if (pol.prepare_only) {
        if(pol.prepared)*pol.prepared=tf;
        else lp_traj_field_free(tf);
        return 0;
    }
    if(pol.started>0)t0=pol.started;
    SearchCtx ctx = {
        .pol = pol, .tb = tb, .tf = pol.prior ? pol.prior : tf,
        .history_hashes = history_hashes,
        .n_history = n_history,
        .has_line_coords = has_root_coord,
        .nodes = pol.prior_nodes, .start_s = t0, .aborted = 0,
        .tt = calloc(TT_SIZE, sizeof(TTEntry))
    };
    if(!ctx.tt){lp_traj_field_free(tf);return 3;}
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
        double selected=-INFINITY;
        int cur_idx = 0;
        for (int i = 0; i < nm; i++) {
            Bd next = root;
            lp_chess_make(&next, &rm[i].mv);
            int pr = rm[i].prior;
            int adj_alpha = alpha > -SCORE_INF + 5000 ? alpha - pr : -SCORE_INF;
            int adj_beta  = beta  <  SCORE_INF - 5000 ? beta  - pr :  SCORE_INF;
            int raw;
            if(pol.temperature>0){
                /* Sampling requires exact root scores, never fail-low bounds. */
                raw=-pvs(&ctx,&next,d-1,-SCORE_INF,SCORE_INF,1);
            }else if (i == 0) {
                raw = -pvs(&ctx, &next, d - 1, -adj_beta, -adj_alpha, 1);
            } else {
                raw = -pvs(&ctx, &next, d - 1, -adj_alpha - 1, -adj_alpha, 1);
                if (!ctx.aborted && raw > adj_alpha && raw < adj_beta)
                    raw = -pvs(&ctx, &next, d - 1, -adj_beta, -adj_alpha, 1);
            }
            if (ctx.aborted) break;
            int sc = raw + pr;
            double value=(double)sc;
            if(pol.temperature>0){
                /* Gumbel-max with a reproducible draw per legal successor.
                 * Iteration and move ordering cannot shift the random stream. */
                uint64_t draw=splitmix64((uint64_t)pol.seed ^ rhash ^ board_hash(&next));
                double u=((double)(draw>>12)+0.5)*0x1p-52;
                value-=pol.temperature*log(-log(u));
            }
            if(value>selected){
                /* A policy prior affects selection, never the position's
                 * value, mate distance or the score reported for review. */
                selected=value;cur_best=raw;cur_idx=i;
                record_line(&ctx,0,rm[i].mv);
            }
            if (sc > alpha) alpha = sc;
        }
        if (ctx.aborted) break;
        /* A cancelled next iteration must leave the last completed PV intact. */
        Bd line=root;
        out->npv=(uint32_t)ctx.lengths[0];
        if(out->npv>LP_CHESS_SEARCH_LINE)out->npv=LP_CHESS_SEARCH_LINE;
        for(uint32_t k=0;k<out->npv;k++){
            lp_chess_move_uci(&ctx.pv[0][k],&line,out->pv[k]);
            lp_chess_make(&line,&ctx.pv[0][k]);
        }
        best_root = rm[cur_idx];
        best_score = cur_best;
        depth_done = d;
        if(pol.completed)
            pol.completed(pol.progress_context,d,best_score,ctx.nodes,(uint64_t)((now()-t0)*1e6),
                          out->db_probes,&out->pv[0][0],out->npv);
        if (cur_idx > 0) {
            RootMove tmp = rm[0]; rm[0] = rm[cur_idx]; rm[cur_idx] = tmp;
        }
        if (abs(best_score) >= SCORE_MATE - 100) break;
    }

    int knn_hits = ctx.tf->knn_hits;
    int traj_curves = 0;
    for (int ci = 0; ci < ctx.tf->ncurves; ci++) if (ctx.tf->curves[ci].plen >= 2) traj_curves++;
    lp_traj_field_free(tf);
    free(ctx.tt);
    if(!depth_done)return 4;

    Bd nb = root; lp_chess_make(&nb, &best_root.mv);
    lp_chess_move_uci(&best_root.mv, &root, out->best_uci);
    lp_chess_san_of(&root, &best_root.mv, legal, nm, 1, out->best_san);
    lp_chess_id_move(&root, &best_root.mv, &out->move_id);
    lp_chess_id_position(&nb, &out->next_position_id);
    lp_chess_transition_id(has_var_id?&var_id:NULL,&out->position_id,&out->next_position_id,&out->claim_id);
    out->score_cp = best_score;
    out->depth_reached = depth_done;
    out->nodes_searched = ctx.nodes;
    out->wall_us = (uint64_t)((now() - t0) * 1e6);
    out->knn_hits = knn_hits;
    out->traj_curves = traj_curves;

    if ((best_root.traj > 0 || best_root.stood) && traj_curves > 0) {
        out->from_book = 1;
        snprintf(out->source, sizeof out->source, "trajectory+frechet");
    } else if (knn_hits > 0 && traj_curves > 0) {
        out->from_book = 0;
        snprintf(out->source, sizeof out->source, "knn4d+frechet");
    } else if (best_root.traj > 0 || (best_root.stood && best_root.rating >= 1500.0)) {
        out->from_book = 1;
        snprintf(out->source, sizeof out->source, "book+search");
    } else {
        out->from_book = 0;
        snprintf(out->source, sizeof out->source, depth_done > 0 ? "search" : "legal");
    }
    return 0;
}
