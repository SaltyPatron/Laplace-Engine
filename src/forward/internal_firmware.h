#ifndef LAPLACE_INTERNAL_FIRMWARE_H
#define LAPLACE_INTERNAL_FIRMWARE_H
#include "program_joint.h"

/* Stable opcode, mnemonic, input dependencies, permitted condition operands.
 * COUPLE consumes indexed holders. BIND and REPLY project local roles.
 * COVER computes reachability. ATTEND commits the field and ends the
 * lifetime of borrowed holder paths. Field operations read that snapshot. */
#define LP_INTERNAL_OPS(X) \
 X(1, COUPLE,        0,                 ALWAYS) \
 X(2, BIND,          HAS(COUPLE),       ALWAYS) \
 X(3, REPLY,         HAS(BIND),         UNRESOLVED) \
 X(4, JOIN,          HAS(COUPLE),       ALWAYS|UNRESOLVED) \
 X(5, COVER,         HAS(BIND),         ALWAYS) \
 X(6, INTERSECT,     HAS(COVER),        REACHABLE|UNRESOLVED) \
 X(7, CURVE,         HAS(COVER),        REACHABLE|UNRESOLVED) \
 X(8, SCAN_COVERAGE, HAS(COVER),        REACHABLE|UNRESOLVED) \
 X(9, ATTEND,        HAS(COVER),        ALWAYS) \
 X(10, EXPAND,       HAS(ATTEND),       UNRESOLVED) \
 X(11, WALK,         HAS(ATTEND),       UNRESOLVED) \
 X(12, CONTEXT,      HAS(ATTEND),       UNRESOLVED) \
 X(13, SPECTRUM,     HAS(ATTEND),       UNRESOLVED) \
 X(14, APPLY,        0,                 UNRESOLVED)

#define LP_OPCODE(code,name,dep,cond) LP_OP_##name=code,
enum { LP_INTERNAL_OPS(LP_OPCODE) };
#undef LP_OPCODE
#define LP_COUNT(code,name,dep,cond) +1
enum { LP_INTERNAL_COUNT=0 LP_INTERNAL_OPS(LP_COUNT) };
#undef LP_COUNT

typedef struct { uint8_t op, guard; } InternalInstruction;
typedef struct {
    lp_id image;
    char notation[96], definition[96];
    InternalInstruction code[LP_INTERNAL_COUNT];
    int count, split;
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

int lp_internal_decode(const uint8_t *,size_t,InternalFirmware *,char *,size_t);
int lp_internal_load(lp_text *,InternalFirmware *,char *,size_t);
FrameProjection lp_internal_prepare(const InternalFirmware *,State *,const LpForwardRequest *);
FrameProjection lp_program_apply(const InternalFirmware *,State *,const LpForwardRequest *);
void lp_internal_retrieve(const InternalFirmware *, State *, const LpForwardRequest *, Field *, Retrieval *);
void lp_internal_expand(const InternalFirmware *, State *, const LpForwardRequest *, Field *, int, int);
#endif
