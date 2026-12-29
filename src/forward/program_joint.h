#ifndef LAPLACE_PROGRAM_JOINT_H
#define LAPLACE_PROGRAM_JOINT_H
#include "program_internal.h"

/* A path containing k distinct anchors needs k ranks and k-1 slices,
 * regardless of its byte length or the number of pairs it supports. */
typedef struct {
    const Hold *path;
    int pivot;
    size_t start, end;
    int predicate;
} JointSlice;
typedef struct {
    lp_vec(int) ranks;
    lp_vec(JointSlice) slices;
    Hold *extra[2];
    PGresult *owner[2];
    int counts[2];
} JointPaths;

void lp_joint_paths(State *st, JointPaths *out, lp_idmap *anchors, lp_idmap *probed,
                    const int *hub, const Hold *rows, int nrows);
void lp_joint_free(JointPaths *out);
int lp_scan_claim_coverage(const State *,const lp_idmap *,const int *,const Hold *,int);
typedef struct {
    Bits anchors;
    int required, bound, first, count, impossible;
    Next *next;
} JointPlan;
int lp_joint_claim_bound(const State *,const lp_idmap *,const int *,const Hold *,int,Bits);
void lp_joint_plan(State *,const Field *,const lp_idmap *,const int *,const Hold *,int,JointPlan *);
void lp_joint_finish(State *,const Field *,JointPlan *,int);
void lp_joint_unknown_suffix(State *,JointPlan *,Bits *);
#endif
