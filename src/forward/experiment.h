#ifndef LAPLACE_EXPERIMENT_H
#define LAPLACE_EXPERIMENT_H

#include "query.h"
#include "walk.h"
#include "contrast.h"

/* A read window on the four tables, plus observations still local to a turn.
 * Paths preserve child identities and repetitions. Text is one rendering. */
typedef struct {
    uint8_t *bytes;
    size_t len;
    lp_id id, claim;
    Ids tokens, witnesses;
    lp_vec(size_t) offsets;
} StateInput;


typedef struct {
    lp_text *tx;
    lp_vec(StateInput) states;
    lp_vec(LpObservation) rows;
    lp_id rel, obj;
    bool paths, direct;
    double min_trust;
    int (*allow_probe)(void *);
    void *context;
} LpExperiment;

typedef struct {
    lp_id id;
    lp_buf text, ids;
    bool valid;
} LpProposal;

unsigned lp_experiment_outcome(const Attested *a,const lp_id *scope,int ns,double min_trust);
bool lp_experiment_load(LpExperiment *x, PGconn *pg, const lp_id *scope, int ns,
                        const lp_id *subjects, size_t count, char **files);
bool lp_experiment_decode(const char *src,size_t len,lp_id *id,Ids *tokens);
size_t lp_experiment_observe(LpExperiment *x, const char *src, size_t n, unsigned outcome);
LpProposal lp_experiment_next(const LpExperiment *x, const LpContrast *r);
LpProposal lp_experiment_transfer(const LpExperiment *x,const LpContrast *r,
                                  size_t base,const size_t *donors);
void lp_proposal_free(LpProposal *p);
void lp_experiment_free(LpExperiment *x);
void lp_json_path(lp_buf *out,const lp_id *ids,size_t n);
void lp_experiment_json(lp_buf *out, const LpExperiment *x, const LpContrast *r,
                        const char *relation, const char *object);
#endif
