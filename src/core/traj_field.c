/* Generic 4D substrate trajectory field (TrajField) implementation. */
#include "traj_field.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

LpTrajField *lp_traj_field_new(void){
    LpTrajField *tf = calloc(1, sizeof *tf);
    if (!tf) return NULL;
    tf->refs=1;
    tf->states = lp_idmap_sized(sizeof(LpTrajState));
    if (!tf->states) { free(tf); return NULL; }
    return tf;
}

LpTrajField *lp_traj_field_retain(LpTrajField *tf){
    if(tf)__atomic_add_fetch(&tf->refs,1,__ATOMIC_RELAXED);
    return tf;
}

void lp_traj_field_free(LpTrajField *tf){
    if (!tf || __atomic_sub_fetch(&tf->refs,1,__ATOMIC_ACQ_REL)) return;
    lp_idmap_free(tf->states);
    free(tf);
}

void lp_traj_field_add_state(LpTrajField *tf, const lp_id *id, double value, double weight, int64_t matches){
    if (!tf || !tf->states || !id || weight <= 0.0) return;
    bool fresh = false;
    LpTrajState *st = (LpTrajState *)lp_idmap_get(tf->states, id, &fresh);
    if (!st) return;
    if (fresh) {
        st->w_sum = weight;
        st->val_w_sum = weight * value;
        st->matches = matches;
    } else {
        st->w_sum += weight;
        st->val_w_sum += weight * value;
        st->matches += matches;
    }
}

int lp_traj_field_lookup_state(const LpTrajField *tf, const lp_id *id, double *value_out, double *weight_out){
    if (!tf || !tf->states || !id) return 0;
    const LpTrajState *st = (const LpTrajState *)lp_idmap_lookup(tf->states, id);
    if (!st || st->w_sum <= 0.0) return 0;
    if (value_out) *value_out = st->val_w_sum / st->w_sum;
    if (weight_out) *weight_out = st->w_sum;
    return 1;
}

void lp_traj_field_add_curve(LpTrajField *tf, const lp_vertex *vx, size_t total_v, size_t match_k,
                             double value, double weight, int64_t matches, double anchor_dist, int from_knn){
    if (!tf || !vx || match_k >= total_v || weight <= 0.0) return;
    size_t pos_end = total_v - match_k;
    if (pos_end > (size_t)LP_TRAJ_MAX_LEN) pos_end = (size_t)LP_TRAJ_MAX_LEN;
    if (pos_end < 1u) return;

    double pos_scale = 1.0 / (1.0 + 4.0 * anchor_dist);
    for (size_t j = 0; j < pos_end; j++) {
        lp_traj_field_add_state(tf, &vx[match_k + j].id, value, weight * pos_scale, matches);
    }

    size_t slice_start = (match_k >= 2u) ? (match_k - 2u) : 0u;
    int seg_len = (int)(total_v - slice_start);
    if (seg_len > LP_TRAJ_MAX_LEN) seg_len = LP_TRAJ_MAX_LEN;
    if (seg_len < 1) return;

    double rank_score = weight / (1.0 + 4.0 * anchor_dist);
    int dst = -1;
    if (tf->ncurves < LP_TRAJ_MAX_CURVES) {
        dst = tf->ncurves++;
    } else {
        double worst = rank_score;
        for (int i = 0; i < tf->ncurves; i++) {
            double s = tf->curves[i].weight / (1.0 + 4.0 * tf->curves[i].anchor_dist);
            if (s < worst) { worst = s; dst = i; }
        }
    }
    if (dst < 0) return;

    LpTrajCurve *c = &tf->curves[dst];
    memset(c, 0, sizeof *c);
    c->vlen = seg_len;
    c->match_offset = (int)(match_k - slice_start);
    for (int j = 0; j < seg_len; j++) c->vids[j] = vx[slice_start + (size_t)j].id;
    c->value = value;
    c->weight = weight;
    c->anchor_dist = anchor_dist;
    c->from_knn = from_knn;
}

void lp_traj_field_resolve_coords(PGconn *pg, LpTrajField *tf, uint64_t *db_probes){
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
    if (coords && has) {
        coords_of(pg, lp_idmap_keys(uniq), (int)nu, coords, has);
        if (db_probes) (*db_probes)++;

        for (int i = 0; i < tf->ncurves; i++) {
            LpTrajCurve *c = &tf->curves[i];
            int complete = 1;
            for (int j = 0; j < c->vlen; j++) {
                int64_t idx = lp_idmap_find(uniq, &c->vids[j]);
                if (idx < 0 || !has[idx]) { complete = 0; break; }
                memcpy(c->pts + (size_t)j * 4u, coords + (size_t)idx * 4u, sizeof(double) * 4u);
            }
            /* Never silently drop missing vertices and fabricate fake adjacencies across gaps. */
            c->plen = complete ? c->vlen : 0;
        }
    }

    free(coords);
    free(has);
    lp_idmap_free(uniq);
}

int lp_traj_field_score_curve(const LpTrajField *tf, const double *query_pts, size_t qlen,
                              int use_dtw, double *value_out, double *weight_sum_out){
    if (value_out) *value_out = 0.0;
    if (weight_sum_out) *weight_sum_out = 0.0;
    if (!tf || !query_pts || qlen < 2u || tf->ncurves <= 0) return 0;

    const double *end_pt = query_pts + (qlen - 1u) * 4u;
    double w_sum = 0.0, val_w_sum = 0.0;

    for (int ci = 0; ci < tf->ncurves; ci++) {
        const LpTrajCurve *c = &tf->curves[ci];
        if (c->plen < 2) continue;
        size_t ms = 0, me = 0;
        double fd = lp_frechet4_sub(query_pts, qlen, c->pts, (size_t)c->plen, &ms, &me);
        if (!isfinite(fd) || fd < 0.0) continue;

        double dtw_term = 0.0;
        if (use_dtw) {
            size_t sub_len = (me >= ms) ? (me - ms + 1u) : 1u;
            size_t dtw_steps = 0;
            double dd = lp_dtw4(query_pts, qlen, c->pts + ms * 4u, sub_len, &dtw_steps);
            double dtw_avg = (dtw_steps > 0 && isfinite(dd) && dd >= 0.0) ? (dd / (double)dtw_steps) : fd;
            dtw_term = 4.0 * dtw_avg;
        }

        double d_end = lp_distance4(end_pt, c->pts + me * 4u);
        double d_goal = lp_distance4(end_pt, c->pts + (size_t)(c->plen - 1) * 4u);
        double d_prox = 0.7 * d_end + 0.3 * d_goal;
        double kern = c->weight / (1.0 + 8.0 * fd + dtw_term + 4.0 * d_prox + 2.0 * c->anchor_dist);
        w_sum += kern;
        val_w_sum += kern * c->value;
    }

    if (w_sum <= 0.0) return 0;
    if (value_out) *value_out = val_w_sum / w_sum;
    if (weight_sum_out) *weight_sum_out = w_sum;
    return 1;
}
