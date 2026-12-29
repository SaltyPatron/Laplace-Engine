/* Generic 4D substrate trajectory field (TrajField): domain-agnostic unpacked 4D entity.coord
 * trajectory windows + unbounded lp_idmap state table + unified Fréchet/DTW/proximity scoring.
 * Shared across chess state trajectories [P0..Pn], Lean/Metamath proof trajectories [G0..Gn],
 * and Forward/OODA text/AST trajectories. */
#ifndef LAPLACE_TRAJ_FIELD_H
#define LAPLACE_TRAJ_FIELD_H

#include "reader.h"
#include "laplace/laplace.h"
#include <stddef.h>
#include <stdint.h>

enum {
    LP_TRAJ_MAX_CURVES = 64,
    LP_TRAJ_MAX_LEN    = 16
};

typedef struct {
    lp_id  vids[LP_TRAJ_MAX_LEN];
    double pts[LP_TRAJ_MAX_LEN * 4];
    int    vlen;
    int    plen;
    int    match_offset;
    double value;       /* signed standing / EV (e.g. White POV in chess, or confidence/reward) */
    double weight;      /* salience / confidence weight */
    double anchor_dist; /* 4D distance from query anchor to nominated neighbor (0 for exact hit) */
    int    from_knn;
} LpTrajCurve;

typedef struct {
    double  w_sum;
    double  val_w_sum;
    int64_t matches;
} LpTrajState;

typedef struct LpTrajField {
    uint32_t refs;
    LpTrajCurve curves[LP_TRAJ_MAX_CURVES];
    int         ncurves;
    lp_idmap   *states;   /* lp_id -> LpTrajState */
    int         knn_hits;
    int         exact_hits;
} LpTrajField;

LpTrajField *lp_traj_field_new(void);
LpTrajField *lp_traj_field_retain(LpTrajField *tf);
void         lp_traj_field_free(LpTrajField *tf);
void         lp_traj_field_add_state(LpTrajField *tf, const lp_id *id, double value, double weight, int64_t matches);
int          lp_traj_field_lookup_state(const LpTrajField *tf, const lp_id *id, double *value_out, double *weight_out);
void         lp_traj_field_add_curve(LpTrajField *tf, const lp_vertex *vx, size_t total_v, size_t match_k,
                                     double value, double weight, int64_t matches, double anchor_dist, int from_knn);
/* ONE batched coords_of lookup unpacking real 4D entity.coord curves; incomplete curves are rejected (plen=0). */
void         lp_traj_field_resolve_coords(PGconn *pg, LpTrajField *tf, uint64_t *db_probes);
/* Unified 4D sub-trajectory Fréchet (+ optional DTW) + endpoint/goal proximity kernel scoring. */
int          lp_traj_field_score_curve(const LpTrajField *tf, const double *query_pts, size_t qlen,
                                       int use_dtw, double *value_out, double *weight_sum_out);

#endif
