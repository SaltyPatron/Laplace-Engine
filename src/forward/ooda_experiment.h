#ifndef LAPLACE_OODA_EXPERIMENT_H
#define LAPLACE_OODA_EXPERIMENT_H
#include "experiment.h"
#include "ooda.h"

typedef struct {
    LpExperiment x;
    char protocol[33];
    const char *origin;
    bool explicit_scope;
    size_t prior;
} LpOodaExperiment;

bool lp_ooda_experiment_open(LpOodaExperiment *e, const LpOodaRequest *req, PGconn *pg,
                             const char *witness, const char *lang, bool explicit_scope);
bool lp_ooda_observation(LpOodaExperiment *e, const LpOodaRequest *req, const LpOodaResult *out,
                         const char *src, size_t len, unsigned outcome, const lp_id *published,
                         bool can_propose, char **next, size_t *next_len);
#endif
