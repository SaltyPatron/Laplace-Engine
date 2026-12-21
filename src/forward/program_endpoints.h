#pragma once
#include "program_internal.h"

/* Hold paths borrow the binary result until the entire wave is reduced. */
typedef struct { PGresult *owner; Hold *rows; int n; } EndpointRows;
EndpointRows read_endpoints(State *, const lp_id *, int, bool need_matches);
EndpointRows read_incoming_edges(State *, const lp_idmap *labels);
EndpointRows read_descriptions(State *, const lp_id *keys, int n);
EndpointRows read_goal_endpoints(State *, const lp_id *, int, const lp_id *goal);
void release_endpoint_rows(EndpointRows *);

/* Store only fields shared by the consumers. The source key is already
 * known. Relation is the second logical operand, including a leading run.
 * Consumers that need interior positions borrow the original packed path. */
typedef struct {
    lp_id to, relation;
    int n, other, property;
    double confidence, weight;
} Endpoint;
typedef struct { Endpoint *rows; int refused; } EndpointBatch;
static inline lp_path endpoint_path(const Hold *row){
    return lp_path_of(row->path,(size_t)row->path_len);
}
EndpointBatch project_endpoints(State *, const lp_id *, int, const Hold *, int, const int *, int, const char *);
void release_endpoints(EndpointBatch *);
void walk_seed_batch(State *, const lp_id *, int, const Hold *, int, const int *, const EndpointBatch *);
