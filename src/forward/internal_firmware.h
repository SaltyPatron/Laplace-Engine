#ifndef LAPLACE_INTERNAL_FIRMWARE_H
#define LAPLACE_INTERNAL_FIRMWARE_H
#include "program_joint.h"

/* Stable opcode, mnemonic, input dependencies, permitted condition operands.
 * RESOLVE decomposes and frames the turn. APPLY evaluates closed witnessed
 * expressions. COUPLE consumes indexed holders. BIND and REPLY project local
 * roles. COVER computes reachability. ATTEND commits the field and ends the
 * lifetime of borrowed holder paths. EXPAND..SPECTRUM enrich the field.
 * ORIENT..SCAN plan and expand. PROPOSE..RECOUPLE run each emission step.
 * WITNESS commits durable turn records when authorized. */
#define LP_INTERNAL_OPS(X) \
 X(1,  COUPLE,        0,                 ALWAYS) \
 X(2,  BIND,          HAS(COUPLE),       ALWAYS) \
 X(3,  REPLY,         HAS(BIND),         UNRESOLVED) \
 X(4,  JOIN,          HAS(COUPLE),       ALWAYS|UNRESOLVED) \
 X(5,  COVER,         HAS(BIND),         ALWAYS) \
 X(6,  INTERSECT,     HAS(COVER),        REACHABLE|UNRESOLVED) \
 X(7,  CURVE,         HAS(COVER),        REACHABLE|UNRESOLVED) \
 X(8,  SCAN_COVERAGE, HAS(COVER),        REACHABLE|UNRESOLVED) \
 X(9,  ATTEND,        HAS(COVER),        ALWAYS) \
 X(10, EXPAND,        HAS(ATTEND),       UNRESOLVED) \
 X(11, WALK,          HAS(ATTEND),       UNRESOLVED) \
 X(12, CONTEXT,       HAS(ATTEND),       UNRESOLVED) \
 X(13, SPECTRUM,      HAS(ATTEND),       UNRESOLVED) \
 X(14, APPLY,         0,                 UNRESOLVED) \
 X(15, RESOLVE,       0,                 ALWAYS) \
 X(16, ORIENT,        HAS(ATTEND),       ALWAYS|UNRESOLVED) \
 X(17, ROUTE,         HAS(ORIENT),       ALWAYS|UNRESOLVED) \
 X(18, SCAN,          HAS(ROUTE),        REACHABLE|UNRESOLVED) \
 X(19, PROPOSE,       HAS(ROUTE),        ALWAYS|UNRESOLVED) \
 X(20, STEER,         HAS(PROPOSE),      ALWAYS|UNRESOLVED) \
 X(21, SELECT,        HAS(STEER),        ALWAYS|UNRESOLVED) \
 X(22, REALIZE,       HAS(SELECT),       ALWAYS|UNRESOLVED) \
 X(23, RECOUPLE,      HAS(REALIZE),      UNRESOLVED) \
 X(24, WITNESS,       HAS(SELECT),       ALWAYS|UNRESOLVED)

#define LP_OPCODE(code,name,dep,cond) LP_OP_##name=code,
enum { LP_INTERNAL_OPS(LP_OPCODE) };
#undef LP_OPCODE
#define LP_COUNT(code,name,dep,cond) +1
enum { LP_INTERNAL_COUNT=0 LP_INTERNAL_OPS(LP_COUNT) };
#undef LP_COUNT

typedef struct { uint8_t op, guard; } InternalInstruction;
typedef struct {
    int    fan_pull, hops, emit, rounds, breadth, walks, steps, window, ooda_rounds;
    int    deduce_pivot, deduce_anchor, deduce_limit;
    double restart, hop_tax;
    double planner_w_relax, planner_w_intersect, planner_w_extend, planner_w_discriminate, planner_emit_floor;
} InternalCostEnvelope;
typedef struct {
    lp_id image;
    char notation[96], definition[96];
    InternalInstruction code[LP_INTERNAL_COUNT];
    int count, split, expand_end, step_start, step_end;
    int has_envelope;
    InternalCostEnvelope env;
} InternalFirmware;

typedef struct Retrieval {
    struct FrameInput *history;
    lp_idmap *keys;
    const int *hub, *positions, *sequence;
    const Hold *rows;
    int nrows,nkeys;
    FrameProjection projection;
    Bits unreachable;
    JointPlan plan;
    int need_field, scan_coverage, nnear;
    Curve *near;
} Retrieval;

typedef struct PlanState PlanState;
typedef struct StepState StepState;
typedef struct WitnessState WitnessState;

void lp_stage_orient(PlanState *);
void lp_stage_route(PlanState *);
void lp_stage_scan(PlanState *);
int  lp_stage_scan_reachable(const PlanState *);

int  lp_stage_propose(StepState *);
int  lp_stage_steer(StepState *);
int  lp_stage_select(StepState *);
int  lp_stage_realize(StepState *);
int  lp_stage_recouple_pending(const StepState *);
void lp_stage_recouple(StepState *);

int  lp_stage_witness(WitnessState *);

int lp_internal_decode(const uint8_t *,size_t,InternalFirmware *,char *,size_t);
int lp_internal_load(lp_text *,InternalFirmware *,char *,size_t);
const InternalCostEnvelope *lp_internal_envelope(void);
FrameProjection lp_internal_prepare(const InternalFirmware *,State *,const LpForwardRequest *);
int lp_apply_number(const Ids *,char *,size_t,lp_id *);
FrameProjection lp_program_apply(const InternalFirmware *,State *,const LpForwardRequest *);
int lp_program_apply_eval_expr(const InternalFirmware *, State *, const LpForwardRequest *,
                               const char *expr, char *result_out, size_t result_cap,
                               double *conf_out, Ids *op_claims_out, const char **reason_out);
FrameProjection lp_program_apply_from_field(const InternalFirmware *, State *,
                                            const LpForwardRequest *, const Field *);
void lp_internal_retrieve(const InternalFirmware *, State *, const LpForwardRequest *, Field *, Retrieval *);
void lp_internal_expand(const InternalFirmware *, State *, const LpForwardRequest *, Field *, int, int);
void lp_internal_plan(const InternalFirmware *, PlanState *, int pending, FILE *receipt_out);
void lp_internal_report_skipped(const InternalFirmware *, FILE *receipt_out);
void lp_internal_report_executed(const InternalFirmware *, FILE *receipt_out,
                                 int ran_expand, int ran_walk, int ran_ctx, int ran_spec,
                                 int ran_orient, int ran_route, int ran_scan);
void lp_program_planner_run(const InternalFirmware *, PlanState *, int expand_pending, int plan_pending, int want_times);
void lp_program_planner_reenter(const InternalFirmware *, PlanState *, int want_times);
int  lp_internal_step(const InternalFirmware *, StepState *, FILE *receipt_out);
int  lp_internal_witness(const InternalFirmware *, WitnessState *, int pending, int reachable, FILE *receipt_out);
#endif
