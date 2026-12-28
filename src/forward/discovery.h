#ifndef LAPLACE_DISCOVERY_H
#define LAPLACE_DISCOVERY_H
#include "experiment.h"

/* A plan is disposable. Only measured outcomes may enter the substrate. */
typedef struct {
    LpProposal candidate;
    bool tied, previously_measured, bound;
    lp_id donor;
    Ids controls, hypotheses;
    size_t changed, matched, alternatives, rejected;
    const char *gap, *action;
} LpDiscovery;

const char *lp_experiment_goal(LpExperiment *x,PGconn *pg,const Firmware *fw,
                               const lp_id *scope,int ns,const lp_id *target);
LpDiscovery lp_discover(const LpExperiment *history, const LpExperiment *local);
void lp_discovery_free(LpDiscovery *d);
void lp_discovery_json(lp_buf *b,const LpDiscovery *d,bool paths);
void lp_json_proposal(lp_buf *b,const LpProposal *p,bool paths,bool measured);

#endif
