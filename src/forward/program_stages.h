#ifndef LAPLACE_PROGRAM_STAGES_H
#define LAPLACE_PROGRAM_STAGES_H
#include "internal_firmware.h"

/* The diagnostic receipt sees tentative steps. Client callbacks see only
 * committed output. Offsets survive reallocations of the text buffer. */
typedef struct {
    size_t begin, end;
    const char *kind;
    int continuity;
    double grounds, confidence;
} PendingStep;

typedef struct {
    Bits target_occ;   /* active occurrence subset driving this middleware step */
    int  op;           /* middleware operator kind (PLAN_OP_*) */
} LpStageSlice;

struct PlanState {
    State *st;
    const LpForwardRequest *req;
    Field *fd;
    const lp_highway *hw;
    const FrameProjection *projection;
    const JointPlan *plan;
    lp_idmap *skipped, *distances;
    const Hold *form_rows;
    int nform_rows;
    lp_idmap *input_keys;
    const int *input_hubs;
    int ordered_checked;
    Bind *bind;
    Readings R;
    lp_id *centre;
    int ncentre, nambig, nbound, capped;
    int ungrounded_oov, scan_coverage, max_emit_eff;
    double mean_role;
    Bits init_operand_mask, shared;
    int prompt_was_coordinated;
    Next *early_next;
    int early_first, early_count, early_checked;
    int need_scan, fd_before_scan, do_orient;
    double t_sc0;
    /* Persistent middleware cursor for re-entrant RECOUPLE dispatch */
    int layer_round_next;
    int relax_done, walk_done, ctx_done, spec_done, scan_done, disc_done;
    int reentry_count;
};

struct StepState {
    State *st;
    const LpForwardRequest *req;
    Field *fd;
    const lp_highway *hw;
    Firmware *fw_ptr;
    FrameProjection *projection;
    const Bind *bind;
    lp_idmap *skipped, *distances;
    Bits init_operand_mask, shared;
    int prompt_was_coordinated;
    Next *early_next;
    int early_first, early_count, early_checked;
    int nambig, ncentre, max_emit_eff, budget, want_times;
    int step, nemit;
    char *out_buf;
    size_t outn;
    const char *disposition, *no_joint;
    double owed0, conf_sum;
    double *basis_raw, *basis_Q;
    int n_basis;
    int step_in_memory_frontier, ordered_first, answer_ready, emitted_content;
    lp_vec(PendingStep) pending;
    /* Per-step working state across PROPOSE -> STEER -> SELECT -> REALIZE -> RECOUPLE */
    Bits anchor_mask, content_mask, clause_operands, rem_operand_anchors;
    int coord_single_clause, joint;
    Prop *pp;
    int np, nt;
    Prop sel;
    size_t n_sel_sub;
    lp_id *sel_sub;
    int open_anchors, open_in_fd;
    PlanState *planner;
    const InternalFirmware *internal;
};

struct WitnessState {
    State *st;
    const LpForwardRequest *req;
    LpForwardResult *out;
    const char *conninfo, *responder, *disposition;
    Ref who, handle, pr, resp;
    lp_id decision_id;
    int ordinal;
    const char *out_buf;
    size_t outn;
};

int lp_program_publish_turn(const WitnessState *ws, LoadStats *stats, lp_id *turn);
int lp_open_anchors_covered_in_field(const State *st, const Field *fd, const lp_highway *hw, const Bits *open_ops,
                                     const lp_id *emitted, int nemit, const lp_idmap *skipped);
double lp_open_mass_covered_in_field(State *st, const Field *fd, const lp_highway *hw, const Bits *open_ops,
                                     const lp_id *emitted, int nemit, const lp_idmap *skipped);

#endif
